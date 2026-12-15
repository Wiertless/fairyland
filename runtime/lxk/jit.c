// Optional JIT mode (docs/JIT.md §3.3, §5 phase 2): a per-process window of executable memory. Guest mmap of
// anonymous memory with PROT_EXEC (RWX included) is served from it; MAP_FIXED/munmap/mprotect work inside it.
//
// S11 (iPad, iPadOS 27): code runs only at addresses a debugger prepared (brk #0xf00d protocol); a prepared page
// remapped anywhere else never runs; an RW alias made with vm_remap writes into it; protection changes on the
// prepared mapping itself work. So each guest page has one address, the prepared one, and lxk keeps a private RW
// alias of the whole window (for patching and zeroing). Per page:
// - W: host rw- at the guest address, guest stores go straight in.  X: host r-x.
// - W -> X on an exec fault (guest may execute) or mprotect(PROT_EXEC without PROT_WRITE): r--, patch svc #0 and
//   mrs/msr tpidr_el0 through the alias (lxconv_patch_jit), r-x. x18 in JIT code is not rewritten (docs/JIT.md §3.2).
// - X -> W on a write fault (guest may write): rw-.
// rw- -> r-x on a prepared page and then running it is [VERIFY] (S11 5e showed rw- + a write only): lx_jit_init runs
// that once (selftest) and leaves JIT mode off if it fails.
// shortcut: syscalls that write into an X page (read() into RWX memory) get EFAULT; flip pages for them if a guest needs it.
// shortcut: window memory is not in lx_vmas: fork children don't get it, /proc/PID/maps doesn't show it.
// shortcut: anonymous memory mapped outside the window can't become executable (mmap RW then mprotect RX: LuaJIT,
// V8); needs window addresses for those mappings (hint placement) before LuaJIT (docs/JIT.md phase 3).
#include "lxk.h"
#include "lxconv.h"
#include <TargetConditionals.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 0x4000ull
#define POOL (256ull << 10)               // stub pool: >= 10000 svc stubs
enum { S_MAPPED = 8, S_X = 16 };          // st[page]: guest PROT_* | these
#define ALIAS(a) ((void *)((a) + delta))

int lx_jit_on;
static uint64_t lo, hi;                   // guest pages [lo, hi); stub pool [hi, hi + POOL); selftest page after it
static uint64_t delta;                    // the RW alias of address a is a + delta
static uint8_t *st;
static struct lxconv_stubpool pool;
static pthread_mutex_t jl = PTHREAD_MUTEX_INITIALIZER;

static uint64_t make_alias(uint64_t x, size_t len) {
	vm_address_t a = 0;
	vm_prot_t cur, max;
	if (vm_remap(mach_task_self(), &a, len, 0, VM_FLAGS_ANYWHERE, mach_task_self(), x, FALSE, &cur, &max, VM_INHERIT_NONE) ||
	    vm_protect(mach_task_self(), a, len, FALSE, VM_PROT_READ | VM_PROT_WRITE))
		return 0;
	return a;
}

#if TARGET_OS_IPHONE
// StikJIT "universal" protocol, serviced by spikes/jit/jitbroker.py (S11): x16 selects, x0/x1 args, x0 result.
// Never without CS_DEBUGGED: an unserviced brk kills the process.
int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
__attribute__((noinline, naked)) static void jit26_detach(void) { __asm__ volatile("mov x16, #0\n brk #0xf00d\n ret"); }
__attribute__((noinline, naked)) static void *jit26_prepare(void *addr, size_t len) {
	__asm__ volatile("mov x16, #1\n brk #0xf00d\n ret");
}
static int debugged(void) { uint32_t f = 0; return !csops(getpid(), 0 /* CS_OPS_STATUS */, &f, sizeof f) && (f & 0x10000000u); }

// Prepared region + its alias, made while the debugger is attached (as S11 did), then detach.
static uint64_t window(size_t len, uint64_t *alias) {
	LOG("JIT WAITING who=lxk pid=%d (60 s for CS_DEBUGGED: spikes/jit/jitbroker.py)", getpid());
	for (int i = 0; i < 600 && !debugged(); i++) usleep(100 * 1000);
	if (!debugged()) { LOG("[lxk] jit: no debugger after 60 s"); return 0; }
	uint64_t x = (uint64_t)jit26_prepare(NULL, len);
	if (x == 0xE0000069u) x = 0;
	*alias = x ? make_alias(x, len) : 0;
	jit26_detach();
	LOG("[lxk] jit: prepared %#llx (%zu MiB), alias %#llx, detached", (unsigned long long)x, len >> 20, (unsigned long long)*alias);
	return x;
}
#else
// macOS (CI): no TXM; anonymous r-x memory of a process without the hardened runtime runs [VERIFY: lxk.yml jit test]
static uint64_t window(size_t len, uint64_t *alias) {
	void *p = mmap(NULL, len, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED) return 0;
	*alias = make_alias((uint64_t)p, len);
	return (uint64_t)p;
}
#endif

static sigjmp_buf tjb;
static void t_fault(int s) { (void)s; siglongjmp(tjb, 1); }

// The guest-page cycle on page p, twice: rw-, store code at p itself, r-x, run it.
static int selftest(uint64_t p) {
	static const int sg[3] = {SIGBUS, SIGSEGV, SIGILL};
	struct sigaction sa = {.sa_handler = t_fault}, old[3];
	for (int i = 0; i < 3; i++) sigaction(sg[i], &sa, &old[i]);
	volatile int ok = 0;
	if (!sigsetjmp(tjb, 1))
		for (int v = 7; v <= 8; v++) {
			if (mprotect((void *)p, PG, PROT_READ | PROT_WRITE)) break;
			((volatile uint32_t *)p)[0] = 0x52800000u | (uint32_t)v << 5;  // mov w0, #v
			((volatile uint32_t *)p)[1] = 0xD65F03C0u;                    // ret
			if (mprotect((void *)p, PG, PROT_READ | PROT_EXEC)) break;
			sys_icache_invalidate((void *)p, 8);
			if (((int (*)(void))p)() != v) break;
			ok = v == 8;
		}
	for (int i = 0; i < 3; i++) sigaction(sg[i], &old[i], NULL);
	return ok;
}

int lx_jit_init(int mib) {
	static int tried;
	if (lx_jit_on) { lx_jit_reset(); return 0; }
	if (tried++) return -1;
	// shortcut: one stub pool at the top must be within b range (±128 MiB) of every page; more needs a pool per 128 MiB
	if (mib > 128) mib = 128;
	if (mib < 1) mib = 1;
	size_t len = (size_t)mib << 20;
	uint64_t a = 0, x = window(len, &a);
	if (!x || !a) { LOG("[lxk] jit: no window (%#llx, alias %#llx): JIT mode off", (unsigned long long)x, (unsigned long long)a); return -1; }
	lo = x;
	hi = x + len - POOL - PG;
	delta = a - x;
	if (!selftest(hi + POOL)) { LOG("[lxk] jit: rw- -> r-x in place does not run: JIT mode off"); return -1; }
	st = calloc((hi - lo) / PG, 1);
	pool = (struct lxconv_stubpool){.rw = ALIAS(hi), .va = hi, .cap = POOL / 4, .target = LX_TARGET_IOS,
	                                .keys = calloc(POOL / 8, sizeof *pool.keys), .nkeys = POOL / 8};
	if (!st || !pool.keys || mprotect((void *)lo, hi - lo, PROT_READ)) { LOG("[lxk] jit: setup failed: JIT mode off"); return -1; }
	lx_jit_on = 1;
	LOG("[lxk] jit: window %#llx-%#llx (%d MiB), stub pool %#llx", (unsigned long long)lo, (unsigned long long)hi, mib,
	    (unsigned long long)hi);
	return 0;
}

int lx_jit_owns(uint64_t a, uint64_t len) { return lx_jit_on && a < hi + POOL + PG && a + len > lo; }

static int apply(size_t i) {  // host protection from the state; caller holds jl
	int g = st[i] & 7;
	int hp = st[i] & S_X ? PROT_READ | PROT_EXEC : g & PROT_WRITE ? PROT_READ | PROT_WRITE : PROT_READ;
	return mprotect((void *)(lo + i * PG), PG, hp);
}

static int to_x(size_t i) {  // caller holds jl
	uint64_t p = lo + i * PG;
	size_t used = pool.used;
	mprotect((void *)p, PG, PROT_READ);  // stores wait (fault, then jl) while the page is scanned
	int n = lxconv_patch_jit(ALIAS(p), p, PG / 4, &pool);
	if (pool.used > used) sys_icache_invalidate((void *)(hi + 4 * used), 4 * (pool.used - used));
	if (n < 0) {
		LOG("[lxk] jit: stub pool full or out of range, page %#llx stays non-executable", (unsigned long long)p);
		apply(i);
		return -1;
	}
	st[i] |= S_X;
	if (apply(i)) { st[i] &= (uint8_t)~S_X; apply(i); return -1; }
	sys_icache_invalidate((void *)p, PG);
	return 0;
}

static int range(uint64_t addr, uint64_t len, size_t *i0, size_t *i1) {
	if ((addr & (PG - 1)) || !len) return -22;
	uint64_t e = (addr + len + PG - 1) & ~(PG - 1);
	if (addr < lo || e > hi) return -22;  // shortcut: ranges partly in the window (or on the pool) are refused
	*i0 = (addr - lo) / PG;
	*i1 = (e - lo) / PG;
	return 0;
}

long lx_jit_mmap(uint64_t addr, uint64_t len, int prot, int fixed) {
	size_t n = (len + PG - 1) / PG, np = (hi - lo) / PG, i0 = 0, i1;
	if (!len) return -22;
	pthread_mutex_lock(&jl);
	if (fixed) {
		if (range(addr, len, &i0, &i1)) { pthread_mutex_unlock(&jl); return addr & (PG - 1) ? -22 : -13; }  // EACCES as without JIT
	} else {
		int hint = addr >= lo && addr < hi && !(addr & (PG - 1)) && (addr - lo) / PG + n <= np;
		for (size_t k = 0; hint && k < n; k++) hint = !(st[(addr - lo) / PG + k] & S_MAPPED);
		if (hint) i0 = (addr - lo) / PG;
		else
			for (size_t run = 0, k = 0; k < np; k++) {  // first fit
				run = st[k] & S_MAPPED ? 0 : run + 1;
				if (run == n) { i0 = k + 1 - n; break; }
				if (k == np - 1) { pthread_mutex_unlock(&jl); return -12; }
			}
	}
	long r = (long)(lo + i0 * PG);
	for (size_t i = i0; i < i0 + n; i++) {
		memset(ALIAS(lo + i * PG), 0, PG);  // prepared pages are not zero (0x69 per page)
		st[i] = (uint8_t)(S_MAPPED | (prot & 7));
		if ((prot & PROT_EXEC) && !(prot & PROT_WRITE) ? to_x(i) : apply(i)) r = -12;
	}
	pthread_mutex_unlock(&jl);
	return r;
}

long lx_jit_protect(uint64_t addr, uint64_t len, int prot) {
	size_t i0, i1;
	if (range(addr, len, &i0, &i1)) return -22;
	long r = 0;
	pthread_mutex_lock(&jl);
	for (size_t i = i0; i < i1; i++) if (!(st[i] & S_MAPPED)) r = -12;
	for (size_t i = i0; i < i1 && !r; i++) {
		st[i] = (uint8_t)((st[i] & (S_MAPPED | S_X)) | (prot & 7));
		if (!(prot & PROT_EXEC)) st[i] &= (uint8_t)~S_X;
		if ((prot & PROT_EXEC) && !(prot & PROT_WRITE) ? to_x(i) : apply(i)) r = -12;  // RWX keeps its W/X state
	}
	pthread_mutex_unlock(&jl);
	return r;
}

long lx_jit_unmap(uint64_t addr, uint64_t len) {
	size_t i0, i1;
	if (range(addr, len, &i0, &i1)) return -22;
	pthread_mutex_lock(&jl);
	for (size_t i = i0; i < i1; i++) { st[i] = 0; apply(i); }  // shortcut: free pages are r-- (S11 verified r--, not ---)
	pthread_mutex_unlock(&jl);
	return 0;
}

void lx_jit_reset(void) {
	if (lx_jit_on) lx_jit_unmap(lo, hi - lo);
}

// SIGSEGV/SIGBUS in guest code: 1 = a W/X switch was made, retry the instruction.
int lx_jit_fault(uint64_t addr, uint64_t pc) {
	int inp = pc >= lo && pc < hi, ina = addr >= lo && addr < hi, r = 0, x = 0;
	if (!lx_jit_on || !(inp || ina)) return 0;
	size_t ip = (pc - lo) / PG, ia = (addr - lo) / PG;
	pthread_mutex_lock(&jl);
	if (inp && (st[ip] & S_MAPPED) && (st[ip] & PROT_EXEC) && !(st[ip] & S_X)) r = x = !to_x(ip);  // fetch from a W page
	// a store into an X page, or a stale fault (another thread switched first): (re)apply W.
	// shortcut: code storing into its own page would switch forever, so it gets the signal; needs store emulation
	// through the alias ("sticky X", docs/JIT.md §3.3)
	else if (ina && (st[ia] & S_MAPPED) && (st[ia] & PROT_WRITE) && !(inp && ip == ia)) {
		st[ia] &= (uint8_t)~S_X;
		r = !apply(ia);
	}
	pthread_mutex_unlock(&jl);
	if (r && lxk_cfg->strace) LOG("[lxk] jit: fault %#llx pc %#llx -> %s", (unsigned long long)addr,
	                              (unsigned long long)pc, x ? "X" : "W");
	return r;
}
