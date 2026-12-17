// Optional JIT mode (docs/JIT.md §3.3, §5 phase 2): a per-process window of executable memory. Guest mmap of
// anonymous memory with PROT_EXEC (RWX included) is served from it; MAP_FIXED/munmap/mprotect work inside it.
//
// S11 (iPad, iPadOS 27): code runs only at addresses a debugger prepared (brk #0xf00d protocol); a prepared page
// remapped anywhere else never runs; an RW alias made with vm_remap writes into it; r-- <-> r-x on the prepared
// mapping works (5d). JIT device run (2026-12-16): a prepared page that was made rw- does not run again after r-x.
// So each guest page has one address, the prepared one, and is only ever r-- or r-x on the host:
// - a page the guest may execute is r-x, otherwise r--; it is patched (svc #0, mrs/msr tpidr_el0 -> stubs, through
//   the alias: lxconv_patch_jit) when it becomes executable. x18 in JIT code is not rewritten (docs/JIT.md §3.2).
// - every guest store into the window faults; lx_jit_fault decodes it, builds the new words in a buffer, patches
//   them there if the page is executable, writes them through the RW alias, invalidates the icache and steps over
//   the store. Patching before the words land: another thread running the page never sees a raw svc.
// Cost: ~3.6-5.6 us per fault (S11 5g); after the faulting store lx_jit_fault runs the guest's next instructions in
// jitemu.c while window stores keep coming, so an emitter loop or a memcpy into the window costs one fault, not one
// per store (docs/JIT.md §3.7).
// Placement: the window sits at the top of the guest arena, right above the guest's code (lxk maps top-down), so
// JITs that want code memory within branch range of their own code (LuaJIT: ±128 MiB of lj_vm) find it there;
// anonymous private mmaps with a hint near the window come from it (mmap RW, mprotect RX later: LuaJIT's mcode).
// shortcut: window memory is not in lx_vmas: fork children don't get it, /proc/PID/maps doesn't show it.
// shortcut: of the syscalls that write guest memory only read/pread64 into the window work (bounce buffer); others EFAULT.
#include "lxk.h"
#include "lxconv.h"
#include "jitemu.h"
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
#include <sys/ucontext.h>
#include <unistd.h>

#define PG 0x4000ull
#define POOL (256ull << 10)               // stub pool: >= 10000 svc stubs
enum { S_MAPPED = 8 };                    // st[page]: guest PROT_* | this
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

static sigjmp_buf tjb;
static void t_fault(int s) { (void)s; siglongjmp(tjb, 1); }

// The guest-page cycle on page p (RW alias p + d), twice: r--, store code through the alias, r-x, run it.
static int selftest(uint64_t p, uint64_t d) {
	static const int sg[3] = {SIGBUS, SIGSEGV, SIGILL};
	struct sigaction sa = {.sa_handler = t_fault}, old[3];
	for (int i = 0; i < 3; i++) sigaction(sg[i], &sa, &old[i]);
	volatile int ok = 0;
	if (!sigsetjmp(tjb, 1))
		for (int v = 7; v <= 8; v++) {
			if (mprotect((void *)p, PG, PROT_READ)) break;
			((volatile uint32_t *)(p + d))[0] = 0x52800000u | (uint32_t)v << 5;  // mov w0, #v
			((volatile uint32_t *)(p + d))[1] = 0xD65F03C0u;                    // ret
			if (mprotect((void *)p, PG, PROT_READ | PROT_EXEC)) break;
			sys_icache_invalidate((void *)p, 8);
			if (((int (*)(void))p)() != v) break;
			ok = v == 8;
		}
	for (int i = 0; i < 3; i++) sigaction(sg[i], &old[i], NULL);
	return ok;
}

// An r-x mapping at want (the arena's top), or 0.
static uint64_t rx_at(uint64_t want, size_t len) {
	return mmap((void *)want, len, PROT_READ | PROT_EXEC, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == (void *)want ? want : 0;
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

// Prepared region + its alias, made while the debugger is attached (as S11 did), then detach. First choice: at want
// (an r-x mapping lxk made there, prepared in place) [VERIFY: S11 prepared only debugserver-allocated regions], checked
// by the self-test before the detach; else a region the debugger allocates anywhere (S11's way).
static uint64_t window(uint64_t want, size_t len, uint64_t *alias) {
	LOG("JIT WAITING who=lxk pid=%d (60 s for CS_DEBUGGED: spikes/jit/jitbroker.py)", getpid());
	for (int i = 0; i < 600 && !debugged(); i++) usleep(100 * 1000);
	if (!debugged()) { LOG("[lxk] jit: no debugger after 60 s"); return 0; }
	uint64_t x = rx_at(want, len) && (uint64_t)jit26_prepare((void *)want, len) == want ? want : 0;
	*alias = x ? make_alias(x, len) : 0;
	if (x && !(*alias && selftest(x + len - PG, *alias - x))) {
		LOG("[lxk] jit: in-arena window at %#llx does not run: debugger-allocated window instead", (unsigned long long)x);
		if (*alias) vm_deallocate(mach_task_self(), *alias, len);
		x = 0;
	}
	if (!x) {
		mmap((void *)want, len, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);  // the arena's reservation again
		x = (uint64_t)jit26_prepare(NULL, len);
		if (x == 0xE0000069u) x = 0;
		*alias = x ? make_alias(x, len) : 0;
	}
	jit26_detach();
	LOG("[lxk] jit: prepared %#llx (%zu MiB), alias %#llx, detached", (unsigned long long)x, len >> 20, (unsigned long long)*alias);
	return x;
}
#else
// macOS (CI): no TXM; anonymous r-x memory of a process without the hardened runtime runs [VERIFY: lxk.yml jit test]
static uint64_t window(uint64_t want, size_t len, uint64_t *alias) {
	uint64_t x = rx_at(want, len);
	*alias = x ? make_alias(x, len) : 0;
	return x;
}
#endif

int lx_jit_init(int mib) {
	static int tried;
	if (lx_jit_on) { lx_jit_reset(); return 0; }
	if (tried++) return -1;
	// shortcut: one stub pool at the top must be within b range (±128 MiB) of every page; more needs a pool per 128 MiB
	if (mib > 128) mib = 128;
	if (mib < 1) mib = 1;
	size_t len = (size_t)mib << 20;
	uint64_t want = lx_arena_hi - len, a = 0, x = window(want, len, &a);
	if (!x || !a) { LOG("[lxk] jit: no window (%#llx, alias %#llx): JIT mode off", (unsigned long long)x, (unsigned long long)a); return -1; }
	lo = x;
	hi = x + len - POOL - PG;
	delta = a - x;
	if (!selftest(hi + POOL, delta)) { LOG("[lxk] jit: r-- -> r-x with stores through the alias does not run: JIT mode off"); return -1; }
	st = calloc((hi - lo) / PG, 1);
	pool = (struct lxconv_stubpool){.rw = ALIAS(hi), .va = hi, .cap = POOL / 4, .target = LX_TARGET_IOS,
	                                .keys = calloc(POOL / 8, sizeof *pool.keys), .nkeys = POOL / 8};
	if (!st || !pool.keys || mprotect((void *)lo, hi - lo, PROT_READ)) { LOG("[lxk] jit: setup failed: JIT mode off"); return -1; }
	if (x == want) lx_arena_hi = want;  // the window is no longer arena: guest mappings go right below it
	lx_jit_on = 1;
	LOG("[lxk] jit: window %#llx-%#llx (%d MiB%s), stub pool %#llx", (unsigned long long)lo, (unsigned long long)hi, mib,
	    x == want ? ", top of the arena" : "", (unsigned long long)hi);
	return 0;
}

int lx_jit_owns(uint64_t a, uint64_t len) { return lx_jit_on && a < hi + POOL + PG && a + len > lo; }

// A hint within 128 MiB of the window: near the guest's code (the window sits right above it), where JITs that
// branch between their code and the binary's ask for code memory (LuaJIT's mcode area: mmap RW, mprotect RX later).
// shortcut: a data mapping hinted there lands in the window too (r--, stores emulated: slow); no such guest seen yet
int lx_jit_near(uint64_t a) { return lx_jit_on && a && a + (128ull << 20) > lo && a < hi + (128ull << 20); }

static int apply(size_t i) {  // host protection from the guest's; caller holds jl
	return mprotect((void *)(lo + i * PG), PG, st[i] & PROT_EXEC ? PROT_READ | PROT_EXEC : PROT_READ);
}

static int patch(uint32_t *rw, uint64_t va, size_t n) {  // caller holds jl; -1: pool full / out of range
	size_t used = pool.used;
	int k = lxconv_patch_jit(rw, va, n, &pool);
	if (pool.used > used) sys_icache_invalidate((void *)(hi + 4 * used), 4 * (pool.used - used));
	if (k < 0) LOG("[lxk] jit: stub pool full or out of range at %#llx", (unsigned long long)va);
	return k < 0 ? -1 : 0;
}

// Host protection for page i, patching it first if it becomes executable; caller holds jl.
static int set_prot(size_t i) {
	uint64_t p = lo + i * PG;
	if ((st[i] & PROT_EXEC) && patch(ALIAS(p), p, PG / 4)) { st[i] &= (uint8_t)~PROT_EXEC; apply(i); return -1; }
	if (apply(i)) return -1;
	if (st[i] & PROT_EXEC) sys_icache_invalidate((void *)p, PG);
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
		if (set_prot(i)) r = -12;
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
		int was = st[i] & PROT_EXEC;
		st[i] = (uint8_t)(S_MAPPED | (prot & 7));
		if (was && (prot & PROT_EXEC) ? apply(i) : set_prot(i)) r = -12;  // already patched: stores patch as they land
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

// Writes n bytes at window address a through the alias, patching words of executable pages before they land (another
// thread may be running the page); caller holds jl. 0 if the guest may not store there.
static int emulate(uint64_t a, const void *src, size_t n) {
	if (a < lo || a + n > hi || a + n < a) return 0;
	for (uint64_t p = a & ~(PG - 1); p < a + n; p += PG)
		if ((st[(p - lo) / PG] & (S_MAPPED | PROT_WRITE)) != (S_MAPPED | PROT_WRITE)) return 0;
	const uint8_t *s = src;
	while (n) {  // chunks of whole words within one page
		uint32_t buf[64];
		uint64_t w0 = a & ~3ull, pe = (a & ~(PG - 1)) + PG, e = a + n;
		if (e > pe) e = pe;
		if (e > w0 + sizeof buf) e = w0 + sizeof buf;
		uint64_t w1 = (e + 3) & ~3ull;
		size_t nw = (w1 - w0) / 4, k = (size_t)(e - a);
		memcpy(buf, ALIAS(w0), 4 * nw);
		memcpy((uint8_t *)buf + (a - w0), s, k);
		if ((st[(w0 - lo) / PG] & PROT_EXEC) && patch(buf, w0, nw)) return 0;
		for (size_t i = 0; i < nw; i++) ((volatile uint32_t *)ALIAS(w0))[i] = buf[i];  // aligned words: no torn instruction
		sys_icache_invalidate((void *)w0, w1 - w0);
		a += k; s += k; n -= k;
	}
	return 1;
}

// read/pread64 into window memory (the host mapping is never writable): into a bounce buffer, then through the alias.
long lx_jit_read(long nr, struct lx_regs *r) {
	uint64_t addr = r->x[1], n = r->x[2] < (1u << 20) ? r->x[2] : (1u << 20);  // a short read, as Linux may give
	pthread_mutex_lock(&jl);
	int ok = addr >= lo && addr + n <= hi;
	for (uint64_t p = addr & ~(PG - 1); ok && p < addr + n; p += PG)
		ok = (st[(p - lo) / PG] & (S_MAPPED | PROT_WRITE)) == (S_MAPPED | PROT_WRITE);
	pthread_mutex_unlock(&jl);
	if (!ok) return -14;  // before reading: no data lost
	void *b = malloc(n ? n : 1);
	if (!b) return -12;
	struct lx_regs c = *r;
	c.x[1] = (uint64_t)b; c.x[2] = n;
	int h = 0;
	long v = sys_fs(nr, &c, &h);
	if (v > 0) {
		pthread_mutex_lock(&jl);
		if (!emulate(addr, b, (size_t)v)) v = -14;  // unmapped meanwhile
		pthread_mutex_unlock(&jl);
	}
	free(b);
	return v;
}

static _Atomic uint64_t n_faults, n_stores, n_insns;

void lx_jit_stats(char *buf, size_t n) {
	snprintf(buf, n, "%llu faults, %llu stores, %llu instructions emulated", (unsigned long long)n_faults,
	         (unsigned long long)n_stores, (unsigned long long)n_insns);
}

// Interpreter memory access (jitemu.h). Guest memory only: window pages by st[], arena pages by their mapping;
// anything else (host memory, the stub pool, unmapped) stops the run, and the guest's own access faults natively.
struct ectx { uint64_t page[4]; int prot[4]; unsigned n, stores; };

static int prot_of(struct ectx *e, uint64_t a) {
	uint64_t p = a & ~(PG - 1);
	for (unsigned i = 0; i < 4; i++) if (e->page[i] == p && e->n > i) return e->prot[i];
	int r = -1;
	if (p >= lo && p < hi) r = st[(p - lo) / PG] & S_MAPPED ? st[(p - lo) / PG] & 7 : -1;
	else if (p >= lx_arena_lo && p < lx_arena_hi) r = lx_vm_prot(p);
	e->page[e->n % 4] = p; e->prot[e->n % 4] = r; e->n++;
	return r;
}

static int allowed(struct ectx *e, uint64_t a, size_t n, int need) {
	if (a + n < a) return 0;
	for (uint64_t p = a & ~(PG - 1); p < a + n; p += PG) { int r = prot_of(e, p); if (r < 0 || (r & need) != need) return 0; }
	return 1;
}

static int e_fetch(void *ctx, uint64_t pc, uint32_t *w) {
	if ((pc & 3) || !allowed(ctx, pc, 4, PROT_EXEC)) return 0;
	*w = *(const uint32_t *)pc;
	return 1;
}

static int e_load(void *ctx, uint64_t a, void *dst, size_t n) {
	if (!allowed(ctx, a, n, PROT_READ)) return 0;
	memcpy(dst, (const void *)a, n);
	return 1;
}

static int e_store(void *ctx, uint64_t a, const void *src, size_t n) {
	struct ectx *e = ctx;
	if (lx_jit_owns(a, n)) {
		pthread_mutex_lock(&jl);
		int r = emulate(a, src, n);
		pthread_mutex_unlock(&jl);
		e->stores += (unsigned)r;
		return r;
	}
	if (!allowed(e, a, n, PROT_WRITE)) return 0;
	memcpy((void *)a, src, n);
	return 1;
}

// SIGSEGV/SIGBUS in guest code at a window address: emulate the store, then go on interpreting while window stores
// keep coming (emitters, copy loops). 1 = done, the context is at the next guest instruction to run natively.
int lx_jit_fault(void *ucv, uint64_t addr) {
	if (!lx_jit_on || addr < lo || addr >= hi) return 0;
	ucontext_t *uc = ucv;
	_STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
	struct emu_cpu c = {.sp = ss->__sp, .pc = ss->__pc, .nzcv = ss->__cpsr >> 28,
	                    .v = (unsigned char (*)[16])(void *)&uc->uc_mcontext->__ns.__v[0]};
	memcpy(c.x, ss->__x, sizeof ss->__x);  // x0..x28
	c.x[29] = ss->__fp;
	c.x[30] = ss->__lr;
	struct ectx e = {0};
	const struct emu_mem m = {e_fetch, e_load, e_store, &e};
	uint32_t w = 0;
	// shortcut: the first instruction must be fetchable as guest code (an exec fault on a non-executable window page
	// is not emulated: the guest gets its SIGSEGV)
	if (!e_fetch(&e, c.pc, &w) || !emu_step(&c, &m, w) || !e.stores) {  // nothing committed: the guest gets its signal
		LOG("[lxk] jit: store not emulated: %08x at pc %#llx to %#llx", w, (unsigned long long)ss->__pc, (unsigned long long)addr);
		return 0;
	}
	// Stop 1024 instructions after the last window store, at 64k in all, or at the first instruction jitemu can't run.
	unsigned n = 1, last = 1;
	for (; n < 65536 && n - last < 1024; n++) {
		unsigned s0 = e.stores;
		if (!e_fetch(&e, c.pc, &w) || !emu_step(&c, &m, w)) break;
		if (e.stores != s0) last = n;
	}
	memcpy(ss->__x, c.x, sizeof ss->__x);
	ss->__fp = c.x[29];
	ss->__lr = c.x[30];
	ss->__sp = c.sp;
	ss->__pc = c.pc;
	ss->__cpsr = (ss->__cpsr & 0x0fffffffu) | c.nzcv << 28;
	n_faults++;
	n_stores += e.stores;
	n_insns += n;
	return 1;
}
