// S11: optional JIT mode (docs/JIT.md §6). csops flags, JIT attempts without a debugger, then the
// StikJIT "universal" brk #0xf00d protocol serviced by spikes/jit/jitbroker.py (debugserver over USB):
// prepare an RX region, vm_remap an RW alias, run code before/after detach, remap tests, cache maintenance.
// TXM is decided by behaviour (the device tree is filtered for apps, SPIKE_TXM): the "plain" path (anon RX + RW
// alias made by us while debugged, never prepared) against the prepared path, each run again after the detach.
// Every "WAITING" line is what spikes/jit/run_s11.sh greps to find the pid to attach to.
#include "run.h"
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/proc.h>

int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define CS_OPS_STATUS 0
#define CS_VALID 0x1
#define CS_GET_TASK_ALLOW 0x4
#define CS_HARD 0x100
#define CS_KILL 0x200
#define CS_ENFORCEMENT 0x1000
#define CS_DEBUGGED 0x10000000
#ifndef MAP_JIT
#define MAP_JIT 0x800
#endif

#define PG 16384u

static void L(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void L(const char *fmt, ...) {
	char b[1000];
	va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
	spike_note(b);
}

static double now_us(void) {
	static mach_timebase_info_data_t tb;
	if (!tb.denom) mach_timebase_info(&tb);
	return (double)mach_absolute_time() * tb.numer / tb.denom / 1000.0;
}

// JIT "syscalls" of the StikJIT universal protocol (x16 selects, x0/x1 args, x0 result). Never call without
// CS_DEBUGGED: an unserviced brk kills the process.
__attribute__((noinline, naked)) static void jit26_detach(void) {
	__asm__ volatile("mov x16, #0\n brk #0xf00d\n ret");
}
__attribute__((noinline, naked)) static void *jit26_prepare(void *addr, size_t len) {
	__asm__ volatile("mov x16, #1\n brk #0xf00d\n ret");
}

static uint32_t cs_flags(void) {
	uint32_t f = 0;
	if (csops(getpid(), CS_OPS_STATUS, &f, sizeof f)) return 0;
	return f;
}

static void log_flags(const char *who, const char *when) {
	uint32_t f = cs_flags();
	L("S11 %s: csops %s = 0x%08x (VALID %d GET_TASK_ALLOW %d HARD %d KILL %d ENFORCEMENT %d DEBUGGED %d)", who, when, f,
	  !!(f & CS_VALID), !!(f & CS_GET_TASK_ALLOW), !!(f & CS_HARD), !!(f & CS_KILL), !!(f & CS_ENFORCEMENT),
	  !!(f & CS_DEBUGGED));
}

// ---- guarded calls: a fault in a test ends that test, not the spike ----
static sigjmp_buf jb;
static volatile int guard_on, fault_sig, fault_mode;  // fault_mode 1: step 5g (unprotect and retry)
static volatile uintptr_t fault_page;

static void on_fault(int sig, siginfo_t *si, void *uc) {
	(void)si; (void)uc;
	if (fault_mode == 1) { vm_protect(mach_task_self(), fault_page, PG, FALSE, VM_PROT_READ | VM_PROT_WRITE); return; }
	if (guard_on) { fault_sig = sig; guard_on = 0; siglongjmp(jb, 1); }
	signal(sig, SIG_DFL);
}

static struct sigaction old_act[4];
static const int fault_sigs[4] = {SIGBUS, SIGSEGV, SIGILL, SIGSYS};
static void guard_install(int on) {
	for (int i = 0; i < 4; i++) {
		if (on) {
			struct sigaction sa = {0};
			sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO | SA_NODEFER;
			sigaction(fault_sigs[i], &sa, &old_act[i]);
		} else sigaction(fault_sigs[i], &old_act[i], NULL);
	}
}

// Calls code at `fn`; returns its w0, or -1000 - signal on a fault.
static long call(uintptr_t fn) {
	fault_sig = 0;
	if (sigsetjmp(jb, 1)) return -1000 - fault_sig;
	guard_on = 1;
	long r = ((int (*)(void))fn)();
	guard_on = 0;
	return r;
}

// Writes `mov w0, #v; ret` through `w` (any writable alias); returns 0, or -1000 - signal on a fault.
static long put(uintptr_t w, int v, uintptr_t x) {
	fault_sig = 0;
	if (sigsetjmp(jb, 1)) return -1000 - fault_sig;
	guard_on = 1;
	((volatile uint32_t *)w)[0] = 0x52800000u | (uint32_t)v << 5;
	((volatile uint32_t *)w)[1] = 0xd65f03c0u;
	guard_on = 0;
	sys_icache_invalidate((void *)x, 8);
	return 0;
}

static const char *pr(vm_prot_t p) {
	static char b[4][4]; static int k;
	char *s = b[k++ & 3];
	s[0] = p & VM_PROT_READ ? 'r' : '-'; s[1] = p & VM_PROT_WRITE ? 'w' : '-'; s[2] = p & VM_PROT_EXECUTE ? 'x' : '-'; s[3] = 0;
	return s;
}

// vm_remap `src` (len bytes, shared) to *dst; FIXED|OVERWRITE when *dst != 0.
static kern_return_t remap(uintptr_t *dst, uintptr_t src, size_t len, vm_prot_t *cur, vm_prot_t *max) {
	vm_address_t a = *dst;
	int fl = a ? VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE : VM_FLAGS_ANYWHERE;
	kern_return_t kr = vm_remap(mach_task_self(), &a, len, 0, fl, mach_task_self(), src, FALSE, cur, max, VM_INHERIT_NONE);
	if (kr == KERN_SUCCESS) *dst = a;
	return kr;
}

static void before_debugger(const char *who) {
	L("S11 %s step 1: JIT attempts without a debugger", who);
	void *p = mmap(NULL, PG, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
	L("S11 %s:   mmap(MAP_JIT, rwx) -> %s %s", who, p == MAP_FAILED ? "FAILED" : "ok", p == MAP_FAILED ? strerror(errno) : "");
	if (p != MAP_FAILED) munmap(p, PG);
	p = mmap(NULL, PG, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
	L("S11 %s:   mmap(anon, r-x) -> %s %s", who, p == MAP_FAILED ? "FAILED" : "ok", p == MAP_FAILED ? strerror(errno) : "");
	if (p != MAP_FAILED) munmap(p, PG);
	p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p != MAP_FAILED) {
		int r = mprotect(p, PG, PROT_READ | PROT_EXEC);
		L("S11 %s:   mprotect(anon rw- -> r-x) -> %d %s", who, r, r ? strerror(errno) : "");
		munmap(p, PG);
	}
}

// Steps 5a-5g after the detach. rx/rw: the prepared region and its RW alias (page 1 is used here).
static void after_detach(const char *who, uintptr_t rx, uintptr_t rw) {
	uintptr_t x1 = rx + PG, w1 = rw + PG;
	vm_prot_t cur, max;
	long r;

	// 5a: RX page remapped anywhere
	put(w1, 51, x1);
	uintptr_t a = 0;
	kern_return_t kr = remap(&a, x1, PG, &cur, &max);
	L("S11 %s step 5a: vm_remap rx page anywhere -> kr %d at 0x%lx cur %s max %s", who, kr, (unsigned long)a, pr(cur), pr(max));
	if (kr == KERN_SUCCESS) {
		sys_icache_invalidate((void *)a, 8);
		r = call(a);
		L("S11 %s:   call -> %ld (expect 51) %s", who, r, r == 51 ? "PASS" : "FAIL");
	}

	// 5b: RX page remapped at a fixed address (over a PROT_NONE reservation)
	void *res = mmap(NULL, 4 * PG, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	uintptr_t f = res == MAP_FAILED ? 0 : (uintptr_t)res + PG;
	if (!f) { L("S11 %s step 5b: reservation failed: %s", who, strerror(errno)); return; }
	put(w1, 52, x1);
	kr = remap(&f, x1, PG, &cur, &max);
	L("S11 %s step 5b: vm_remap rx page FIXED at 0x%lx -> kr %d cur %s max %s", who, (unsigned long)f, kr, pr(cur), pr(max));
	if (kr == KERN_SUCCESS) {
		sys_icache_invalidate((void *)f, 8);
		r = call(f);
		L("S11 %s:   call -> %ld (expect 52) %s", who, r, r == 52 ? "PASS" : "FAIL");
	}

	// 5c: replace that RX mapping with the RW alias, write at the fixed address, put RX back, call
	if (kr == KERN_SUCCESS) {
		kr = remap(&f, w1, PG, &cur, &max);
		L("S11 %s step 5c: replace FIXED rx with rw alias -> kr %d cur %s max %s", who, kr, pr(cur), pr(max));
		if (kr == KERN_SUCCESS && !(cur & VM_PROT_WRITE)) {
			kern_return_t k2 = vm_protect(mach_task_self(), f, PG, FALSE, VM_PROT_READ | VM_PROT_WRITE);
			L("S11 %s:   vm_protect rw -> kr %d", who, k2);
		}
		if (kr == KERN_SUCCESS) {
			r = put(f, 53, x1);
			L("S11 %s:   write at the fixed address -> %ld", who, r);
			kr = remap(&f, x1, PG, &cur, &max);
			L("S11 %s:   replace back with rx -> kr %d cur %s max %s", who, kr, pr(cur), pr(max));
			if (kr == KERN_SUCCESS && r == 0) {
				sys_icache_invalidate((void *)f, 8);
				r = call(f);
				L("S11 %s:   call -> %ld (expect 53) %s", who, r, r == 53 ? "PASS" : "FAIL");
				if (r == 53) {
					double t0 = now_us();
					int n = 0;
					for (; n < 10000; n++) {
						if (remap(&f, w1, PG, &cur, &max) || remap(&f, x1, PG, &cur, &max)) break;
					}
					L("S11 %s:   %d rx->rw->rx swaps: %.2f us each", who, n, (now_us() - t0) / (n ? n : 1));
					put(w1, 54, f);
					r = call(f);
					L("S11 %s:   call after swaps -> %ld (expect 54) %s", who, r, r == 54 ? "PASS" : "FAIL");
				}
			}
		}
	}

	// 5d: protection toggles within max (rx alias r-- / r-x; rw alias r-- / rw-)
	kern_return_t k1 = vm_protect(mach_task_self(), x1, PG, FALSE, VM_PROT_READ);
	kern_return_t k2 = vm_protect(mach_task_self(), x1, PG, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	put(w1, 55, x1);
	r = call(x1);
	L("S11 %s step 5d: rx alias -> r-- kr %d, -> r-x kr %d, call -> %ld (expect 55) %s", who, k1, k2, r, r == 55 ? "PASS" : "FAIL");
	k1 = vm_protect(mach_task_self(), w1, PG, FALSE, VM_PROT_READ);
	k2 = vm_protect(mach_task_self(), w1, PG, FALSE, VM_PROT_READ | VM_PROT_WRITE);
	r = put(w1, 56, x1);
	long r2 = call(x1);
	L("S11 %s:   rw alias -> r-- kr %d, -> rw- kr %d, write -> %ld, call -> %ld (expect 56) %s", who, k1, k2, r, r2,
	  r2 == 56 ? "PASS" : "FAIL");

	// 5e: mprotect the RX alias itself to rw- (expect failure, or success without real write access)
	int m = mprotect((void *)x1, PG, PROT_READ | PROT_WRITE);
	int me = errno;
	r = m == 0 ? put(x1, 57, x1) : 0;
	L("S11 %s step 5e: mprotect(rx alias, rw-) -> %d %s; write -> %ld", who, m, m ? strerror(me) : "", r);
	mprotect((void *)x1, PG, PROT_READ | PROT_EXEC);

	// 5f: fresh anonymous memory after the detach: mmap r-x, and rw- written then mprotect r-x
	void *p = mmap(NULL, PG, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
	L("S11 %s step 5f: mmap(anon, r-x) -> %s %s", who, p == MAP_FAILED ? "FAILED" : "ok", p == MAP_FAILED ? strerror(errno) : "");
	if (p != MAP_FAILED) munmap(p, PG);
	p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p != MAP_FAILED) {
		put((uintptr_t)p, 58, (uintptr_t)p);
		m = mprotect(p, PG, PROT_READ | PROT_EXEC);
		me = errno;
		r = m == 0 ? call((uintptr_t)p) : 0;
		L("S11 %s:   anon rw- written, mprotect r-x -> %d %s, call -> %ld (58 = single-mapping flip works)", who, m,
		  m ? strerror(me) : "", r);
		munmap(p, PG);
	}

	// 5g: write-fault round trip (fault -> handler unprotects -> store retried), plus vm_protect alone
	p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p != MAP_FAILED) {
		fault_page = (uintptr_t)p;
		double t0 = now_us();
		for (int i = 0; i < 10000; i++) {
			vm_protect(mach_task_self(), fault_page, PG, FALSE, VM_PROT_READ);
			vm_protect(mach_task_self(), fault_page, PG, FALSE, VM_PROT_READ | VM_PROT_WRITE);
		}
		double prot = (now_us() - t0) / 10000;
		fault_mode = 1;
		t0 = now_us();
		for (int i = 0; i < 10000; i++) {
			vm_protect(mach_task_self(), fault_page, PG, FALSE, VM_PROT_READ);
			((volatile uint32_t *)p)[i & 1023] = (uint32_t)i;
		}
		double flt = (now_us() - t0) / 10000;
		fault_mode = 0;
		L("S11 %s step 5g: vm_protect pair %.2f us; protect + write fault + unprotect in handler %.2f us", who, prot, flt);
		munmap(p, PG);
	}
}

// Step 6: EL0 cache maintenance on both aliases.
static void cache_ops(const char *who, uintptr_t rx, uintptr_t rw) {
	uint64_t ctr = 0;
	fault_sig = 0;
	if (sigsetjmp(jb, 1)) { L("S11 %s step 6: mrs ctr_el0 faulted (signal %d)", who, fault_sig); return; }
	guard_on = 1;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	guard_on = 0;
	L("S11 %s step 6: CTR_EL0 = 0x%llx (IDC %d DIC %d, DminLine %d B, IminLine %d B)", who, (unsigned long long)ctr,
	  (int)(ctr >> 28 & 1), (int)(ctr >> 29 & 1), 4 << (ctr >> 16 & 15), 4 << (ctr & 15));
	const char *what[2] = {"dc cvau on rw alias + dsb ish", "ic ivau on rx alias + dsb ish + isb"};
	for (int k = 0; k < 2; k++) {
		fault_sig = 0;
		if (sigsetjmp(jb, 1)) { L("S11 %s:   %s -> FAULT signal %d", who, what[k], fault_sig); continue; }
		guard_on = 1;
		if (k == 0) __asm__ volatile("dc cvau, %0\n dsb ish" ::"r"(rw) : "memory");
		else __asm__ volatile("ic ivau, %0\n dsb ish\n isb" ::"r"(rx) : "memory");
		guard_on = 0;
		L("S11 %s:   %s -> ok", who, what[k]);
	}
}

// One process's run. ext: 0 = app (also prepares a second, 512 MiB region), 1 = extension.
void spike_s11(int ext) {
	const char *who = ext ? "ext" : "app";
	char ver[64] = "", hw[64] = "";
	size_t n = sizeof ver; sysctlbyname("kern.osversion", ver, &n, NULL, 0);
	n = sizeof hw; sysctlbyname("hw.machine", hw, &n, NULL, 0);
	L("S11 %s: pid %d, %s, kern.osversion %s, available %zu MiB", who, getpid(), hw, ver, os_proc_available_memory() >> 20);
	log_flags(who, "at start");
	guard_install(1);
	before_debugger(who);

	// Wait for the broker (run_s11.sh greps this line).
	L("S11 WAITING who=%s pid=%d (90 s for CS_DEBUGGED)", who, getpid());
	double t0 = now_us();
	while (!(cs_flags() & CS_DEBUGGED) && now_us() - t0 < 90e6) usleep(100 * 1000);
	if (!(cs_flags() & CS_DEBUGGED)) {
		L("S11 %s: no debugger after 90 s: JIT steps skipped", who);
		guard_install(0);
		L("S11 %s done", who);
		return;
	}
	L("S11 %s: CS_DEBUGGED after %.1f s", who, (now_us() - t0) / 1e6);
	log_flags(who, "debugged");

	// Step 3: plain path (enough on non-TXM devices): our own anon r-x + RW alias, no prepare.
	uintptr_t prx = 0, prw = 0;
	long plain_before = -1, plain_after = -1, prep_before = -1, prep_after = -1;
	{
		void *p = mmap(NULL, PG, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
		int e = errno;
		vm_prot_t pc = 0, pm = 0;
		kern_return_t pk = -1;
		if (p != MAP_FAILED) {
			prx = (uintptr_t)p;
			pk = remap(&prw, prx, PG, &pc, &pm);
			if (pk == KERN_SUCCESS) pk = vm_protect(mach_task_self(), prw, PG, FALSE, VM_PROT_READ | VM_PROT_WRITE);
		}
		long w = pk == KERN_SUCCESS ? put(prw, 31, prx) : -1;
		plain_before = w == 0 ? call(prx) : -1;
		L("S11 %s step 3: plain: mmap(anon r-x) %s %s, alias kr %d cur %s max %s, write -> %ld, call -> %ld (expect 31) %s",
		  who, p == MAP_FAILED ? "FAILED" : "ok", p == MAP_FAILED ? strerror(e) : "", pk, pr(pc), pr(pm), w, plain_before,
		  plain_before == 31 ? "PASS" : "FAIL");
		if (pk != KERN_SUCCESS) prw = 0;
		// single mapping flip while debugged: rw- written, then mprotect r-x
		p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p != MAP_FAILED) {
			put((uintptr_t)p, 32, (uintptr_t)p);
			int m = mprotect(p, PG, PROT_READ | PROT_EXEC);
			e = errno;
			long c3 = m == 0 ? call((uintptr_t)p) : -1;
			L("S11 %s:   plain flip: anon rw- written, mprotect r-x -> %d %s, call -> %ld (expect 32)", who, m, m ? strerror(e) : "", c3);
		}
	}

	// Step 4: prepare 64 MiB, RW alias, run.
	size_t len = 64u << 20;
	size_t av0 = os_proc_available_memory();
	t0 = now_us();
	uintptr_t rx = (uintptr_t)jit26_prepare(NULL, len);
	double tp = (now_us() - t0) / 1e3;
	size_t av1 = os_proc_available_memory();
	L("S11 %s step 4: prepare(0, 64 MiB) -> 0x%lx in %.0f ms (%.2f ms/MiB); available %zu -> %zu MiB", who,
	  (unsigned long)rx, tp, tp / 64, av0 >> 20, av1 >> 20);
	if (!rx || rx == 0xE0000069u) {
		L("S11 %s: prepare failed; detaching", who);
		jit26_detach();
		log_flags(who, "after detach");
		goto verdict;
	}
	uintptr_t rw = 0;
	vm_prot_t cur, max;
	kern_return_t kr = remap(&rw, rx, len, &cur, &max);
	L("S11 %s:   vm_remap alias -> kr %d at 0x%lx cur %s max %s", who, kr, (unsigned long)rw, pr(cur), pr(max));
	if (kr == KERN_SUCCESS) {
		kr = vm_protect(mach_task_self(), rw, len, FALSE, VM_PROT_READ | VM_PROT_WRITE);
		L("S11 %s:   vm_protect alias rw- -> kr %d", who, kr);
	}
	long r = kr == KERN_SUCCESS ? put(rw, 42, rx) : -1;
	long c = r == 0 ? call(rx) : -1;
	L("S11 %s:   write via alias -> %ld, call rx before detach -> %ld (expect 42) %s", who, r, c, c == 42 ? "PASS" : "FAIL");
	prep_before = c;

	if (!ext) {  // second, bigger region: prepare cost and memory at 512 MiB
		size_t big = 512u << 20;
		av0 = os_proc_available_memory();
		t0 = now_us();
		uintptr_t rx2 = (uintptr_t)jit26_prepare(NULL, big);
		tp = (now_us() - t0) / 1e3;
		av1 = os_proc_available_memory();
		L("S11 %s step 4e: prepare(0, 512 MiB) -> 0x%lx in %.0f ms (%.2f ms/MiB); available %zu -> %zu MiB", who,
		  (unsigned long)rx2, tp, tp / 512, av0 >> 20, av1 >> 20);
		if (rx2 && rx2 != 0xE0000069u) {
			kr = vm_deallocate(mach_task_self(), rx2, big);
			L("S11 %s:   vm_deallocate 512 MiB -> kr %d, available %zu MiB", who, kr, os_proc_available_memory() >> 20);
		}
	}

	t0 = now_us();
	jit26_detach();
	L("S11 %s step 4c: detached in %.0f ms", who, (now_us() - t0) / 1e3);
	log_flags(who, "after detach");
	if (kr == KERN_SUCCESS) {
		r = put(rw, 43, rx);
		c = r == 0 ? call(rx) : -1;
		L("S11 %s step 4d: write via alias -> %ld, call rx after detach -> %ld (expect 43) %s", who, r, c,
		  c == 43 ? "PASS" : "FAIL");
		prep_after = c;
		after_detach(who, rx, rw);
		cache_ops(who, rx, rw);
	}
verdict:
	if (prw) {
		long w = put(prw, 33, prx);
		plain_after = w == 0 ? call(prx) : -1;
		L("S11 %s step 4f: plain region after detach: write -> %ld, call -> %ld (expect 33) %s", who, w, plain_after,
		  plain_after == 33 ? "PASS" : "FAIL");
	}
	L("S11 VERDICT %s: plain (attach only) before/after detach %s/%s; prepared before/after detach %s/%s -> %s", who,
	  plain_before == 31 ? "ok" : "no", plain_after == 33 ? "ok" : "no", prep_before == 42 ? "ok" : "no",
	  prep_after == 43 ? "ok" : "no",
	  plain_after == 33 ? "attach+detach is enough (non-TXM behaviour)"
	  : prep_after == 43 ? "prepare protocol needed (TXM behaviour)" : "no JIT path worked");
	guard_install(0);
	L("S11 %s done", who);
}

extern int s5_count, s11_mode;

// App side: the app's own run, then one extension process doing the same (S5 launcher, one request).
void spike_s11_host(const char *docs) {
	spike_s11(0);
	L("S11: starting one extension process");
	s11_mode = 1;
	s5_count = 1;
	spike_s5(docs);
}
#else
void spike_s11(int ext) { (void)ext; }
void spike_s11_host(const char *docs) { (void)docs; }
#endif
