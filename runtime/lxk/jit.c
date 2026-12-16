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
// Cost: one fault per store, ~3.6-5.6 us (S11 5g: protect + write fault + unprotect in a handler).
// shortcut: one store per fault; emulate the run of stores that follows (JIT emitters write instruction after
// instruction) in the same fault when the cost shows up (LuaJIT, docs/JIT.md phase 3).
// shortcut: syscalls that write into the window (read() into RWX memory) get EFAULT; copy through the alias if a guest needs it.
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

// The guest-page cycle on page p, twice: r--, store code through the alias, r-x, run it.
static int selftest(uint64_t p) {
	static const int sg[3] = {SIGBUS, SIGSEGV, SIGILL};
	struct sigaction sa = {.sa_handler = t_fault}, old[3];
	for (int i = 0; i < 3; i++) sigaction(sg[i], &sa, &old[i]);
	volatile int ok = 0;
	if (!sigsetjmp(tjb, 1))
		for (int v = 7; v <= 8; v++) {
			if (mprotect((void *)p, PG, PROT_READ)) break;
			((volatile uint32_t *)ALIAS(p))[0] = 0x52800000u | (uint32_t)v << 5;  // mov w0, #v
			((volatile uint32_t *)ALIAS(p))[1] = 0xD65F03C0u;                    // ret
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
	if (!selftest(hi + POOL)) { LOG("[lxk] jit: r-- -> r-x with stores through the alias does not run: JIT mode off"); return -1; }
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

// A guest store: address, bytes, base register writeback.
struct store { uint64_t addr, wb_val; int wb, rn, n; uint8_t d[64]; };

static uint64_t xr(const _STRUCT_ARM_THREAD_STATE64 *ss, int n, int sp) {  // n == 31: sp or xzr
	return n == 31 ? (sp ? ss->__sp : 0) : n == 29 ? ss->__fp : n == 30 ? ss->__lr : ss->__x[n];
}

// Decodes the store instruction w (str/strb/strh/stur/sttr/stp/stnp, GPR and SIMD, unsigned-offset, imm9 pre/post,
// register offset; dc zva). Returns 0 for anything else (loads, atomics, exclusives, st1..st4).
static int decode(const ucontext_t *uc, uint32_t w, struct store *o) {
	const _STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
	int v = (w >> 26) & 1, rt = w & 31, rn = (w >> 5) & 31, cls = (w >> 27) & 7, sz, post = 0, wb = 0, pair = 0, rt2 = 0;
	int64_t off = 0;
	memset(o, 0, sizeof *o);
	if ((w & 0xFFFFFFE0u) == 0xD50B7420u) {  // dc zva: shortcut: 64-byte blocks (Apple cores' DCZID_EL0) [VERIFY]
		o->addr = xr(ss, rt, 0) & ~63ull;
		return o->n = 64;
	}
	if (cls == 5 && !((w >> 25) & 1)) {  // stp/stnp: 0 no-allocate, 1 post, 2 offset, 3 pre
		int opc = (int)(w >> 30), idx = (w >> 23) & 3;
		if ((w >> 22) & 1 || opc == 3 || (!v && opc == 1)) return 0;  // ldp, stgp
		sz = v ? 4 << opc : opc ? 8 : 4;
		off = ((int64_t)((uint64_t)((w >> 15) & 0x7f) << 57) >> 57) * sz;
		post = idx == 1; wb = idx == 1 || idx == 3; pair = 1; rt2 = (w >> 10) & 31;
	} else if (cls == 7) {
		int size = (int)(w >> 30), opc = (w >> 22) & 3, b = (w >> 24) & 3;
		if (opc == 1 || opc == 3 || (opc == 2 && !(v && size == 0))) return 0;  // loads, prfm
		sz = opc == 2 ? 16 : 1 << size;
		if (b == 1) off = (int64_t)((w >> 10) & 0xfff) * sz;
		else if (b == 0 && !((w >> 21) & 1)) {  // stur, post, sttr, pre
			int k = (w >> 10) & 3;
			off = (int64_t)((uint64_t)((w >> 12) & 0x1ff) << 55) >> 55;
			post = k == 1; wb = k == 1 || k == 3;
		} else if (b == 0 && ((w >> 10) & 3) == 2) {  // register offset
			uint64_t m = xr(ss, (w >> 16) & 31, 0);
			int opt = (w >> 13) & 7;
			if (opt == 2) m = (uint32_t)m;
			else if (opt == 6) m = (uint64_t)(int64_t)(int32_t)m;
			else if (opt != 3 && opt != 7) return 0;
			off = (int64_t)(m << ((w >> 12) & 1 ? __builtin_ctz((unsigned)sz) : 0));
		} else return 0;
	} else return 0;
	uint64_t base = xr(ss, rn, 1);
	o->addr = post ? base : base + (uint64_t)off;
	o->wb = wb; o->rn = rn; o->wb_val = base + (uint64_t)off;
	for (int k = 0; k <= pair; k++) {
		int r = k ? rt2 : rt;
		if (v) memcpy(o->d + k * sz, &uc->uc_mcontext->__ns.__v[r], (size_t)sz);
		else { uint64_t x = xr(ss, r, 0); memcpy(o->d + k * sz, &x, (size_t)sz); }  // little endian: low bytes
	}
	return o->n = sz * (pair + 1);
}

// Performs store o through the alias; caller holds jl. 0 if not a store the guest may make.
static int emulate(const struct store *o) {
	uint64_t a = o->addr, w0 = a & ~3ull, w1 = (a + (uint64_t)o->n + 3) & ~3ull;
	if (a < lo || a + (uint64_t)o->n > hi) return 0;
	for (uint64_t p = a & ~(PG - 1); p < a + (uint64_t)o->n; p += PG)
		if ((st[(p - lo) / PG] & (S_MAPPED | PROT_WRITE)) != (S_MAPPED | PROT_WRITE)) return 0;
	uint32_t buf[18];
	size_t nw = (w1 - w0) / 4;
	memcpy(buf, ALIAS(w0), 4 * nw);
	memcpy((uint8_t *)buf + (a - w0), o->d, (size_t)o->n);
	for (size_t k = 0; k < nw; k++)  // before the words land: another thread may be running the page
		if ((st[(w0 + 4 * k - lo) / PG] & PROT_EXEC) && patch(buf + k, w0 + 4 * k, 1)) return 0;
	for (size_t k = 0; k < nw; k++) ((volatile uint32_t *)ALIAS(w0))[k] = buf[k];  // aligned words: no torn instruction
	sys_icache_invalidate((void *)w0, w1 - w0);
	return 1;
}

// SIGSEGV/SIGBUS in guest code at a window address: emulate the store. 1 = done, pc moved past it.
int lx_jit_fault(void *ucv, uint64_t addr) {
	if (!lx_jit_on || addr < lo || addr >= hi) return 0;
	ucontext_t *uc = ucv;
	_STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
	uint32_t w = *(const uint32_t *)ss->__pc;
	struct store o;
	int r = 0;
	if (decode(uc, w, &o)) {
		pthread_mutex_lock(&jl);
		r = emulate(&o);
		pthread_mutex_unlock(&jl);
	}
	if (!r) {
		LOG("[lxk] jit: store not emulated: %08x at pc %#llx to %#llx", w, (unsigned long long)ss->__pc, (unsigned long long)addr);
		return 0;
	}
	if (o.wb) {
		if (o.rn == 31) ss->__sp = o.wb_val;
		else if (o.rn == 29) ss->__fp = o.wb_val;
		else if (o.rn == 30) ss->__lr = o.wb_val;
		else ss->__x[o.rn] = o.wb_val;
	}
	ss->__pc += 4;
	return 1;
}
