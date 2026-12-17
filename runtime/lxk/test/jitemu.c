// jitemu (runtime/lxk/jitemu.c) against the CPU: random instructions of each class jitemu runs, with random
// registers, executed once by jitemu and once natively (a trampoline copied to RWX memory with the instruction in
// its slot); registers, flags, SIMD registers and memory must match. Linux aarch64 (qemu-aarch64 or native arm64),
// no libc: built by tools/lxconv/test/run.sh with -nostdlib, entry = main. Prints "jitemu ok N".
#include "../jitemu.h"
#include <stdint.h>

static long sys6(long nr, long a, long b, long c, long d, long e, long f) {
	register long x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d,
	                  x4 __asm__("x4") = e, x5 __asm__("x5") = f, x8 __asm__("x8") = nr;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
	return x0;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sys6(64, 1, (long)s, n, 0, 0, 0); }
static void hex(uint64_t v) {
	char b[19] = "0x";
	for (int i = 0; i < 16; i++) b[2 + i] = "0123456789abcdef"[v >> (60 - 4 * i) & 15];
	b[18] = 0;
	out(b);
}
static void dec(unsigned long v) {
	char b[21];
	int i = 20;
	b[i] = 0;
	do b[--i] = (char)('0' + v % 10); while (v /= 10);
	out(b + i);
}
static __attribute__((noreturn)) void quit(int code) { for (;;) sys6(94, code, 0, 0, 0, 0, 0); }
void *memcpy(void *d, const void *s, unsigned long n) {
	char *p = d;
	const char *q = s;
	if (!(((uint64_t)p | (uint64_t)q | n) & 7)) {  // the mem snapshots: 8 bytes at a time
		for (; n; n -= 8, p += 8, q += 8) *(volatile uint64_t *)p = *(const uint64_t *)q;
		return d;
	}
	while (n--) *p++ = *q++;
	return d;
}
void *memset(void *d, int c, unsigned long n) { char *p = d; while (n--) *p++ = (char)c; return d; }
int memcmp(const void *a, const void *b, unsigned long n) {
	const unsigned char *p = a, *q = b;
	for (; n >= 8 && !(((uint64_t)p | (uint64_t)q) & 7); n -= 8, p += 8, q += 8)
		if (*(const uint64_t *)p != *(const uint64_t *)q) break;
	for (; n; n--, p++, q++) if (*p != *q) return *p - *q;
	return 0;
}

struct st { uint64_t x[29], marker, pad[2], nzcv, pad2; unsigned char v[32][16]; };  // nzcv at 256, v at 272
_Static_assert(__builtin_offsetof(struct st, nzcv) == 256 && __builtin_offsetof(struct st, v) == 272, "layout");

// tramp(struct st *): loads x0-x28, nzcv, v0-v31, x29 = 0; runs slot; x29 = 1 (skipped by a taken branch to +8);
// stores everything back.
void tramp(struct st *);
extern const uint32_t tramp_slot[], tramp_end[];
__asm__(".text\n.globl tramp\ntramp:\n"
        "stp x29, x30, [sp, #-160]!\n stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n"
        "stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n"
        "stp d12, d13, [sp, #128]\n stp d14, d15, [sp, #144]\n"
        "mov x30, x0\n ldr x0, [x30, #256]\n msr nzcv, x0\n add x0, x30, #272\n"
        "ld1 {v0.16b-v3.16b}, [x0], #64\n ld1 {v4.16b-v7.16b}, [x0], #64\n ld1 {v8.16b-v11.16b}, [x0], #64\n"
        "ld1 {v12.16b-v15.16b}, [x0], #64\n ld1 {v16.16b-v19.16b}, [x0], #64\n ld1 {v20.16b-v23.16b}, [x0], #64\n"
        "ld1 {v24.16b-v27.16b}, [x0], #64\n ld1 {v28.16b-v31.16b}, [x0], #64\n"
        "ldp x0, x1, [x30, #0]\n ldp x2, x3, [x30, #16]\n ldp x4, x5, [x30, #32]\n ldp x6, x7, [x30, #48]\n"
        "ldp x8, x9, [x30, #64]\n ldp x10, x11, [x30, #80]\n ldp x12, x13, [x30, #96]\n ldp x14, x15, [x30, #112]\n"
        "ldp x16, x17, [x30, #128]\n ldp x18, x19, [x30, #144]\n ldp x20, x21, [x30, #160]\n ldp x22, x23, [x30, #176]\n"
        "ldp x24, x25, [x30, #192]\n ldp x26, x27, [x30, #208]\n ldr x28, [x30, #224]\n mov x29, #0\n"
        ".globl tramp_slot\ntramp_slot:\n nop\n mov x29, #1\n"
        "stp x0, x1, [x30, #0]\n stp x2, x3, [x30, #16]\n stp x4, x5, [x30, #32]\n stp x6, x7, [x30, #48]\n"
        "stp x8, x9, [x30, #64]\n stp x10, x11, [x30, #80]\n stp x12, x13, [x30, #96]\n stp x14, x15, [x30, #112]\n"
        "stp x16, x17, [x30, #128]\n stp x18, x19, [x30, #144]\n stp x20, x21, [x30, #160]\n stp x22, x23, [x30, #176]\n"
        "stp x24, x25, [x30, #192]\n stp x26, x27, [x30, #208]\n stp x28, x29, [x30, #224]\n"
        "mrs x0, nzcv\n str x0, [x30, #256]\n add x0, x30, #272\n"
        "st1 {v0.16b-v3.16b}, [x0], #64\n st1 {v4.16b-v7.16b}, [x0], #64\n st1 {v8.16b-v11.16b}, [x0], #64\n"
        "st1 {v12.16b-v15.16b}, [x0], #64\n st1 {v16.16b-v19.16b}, [x0], #64\n st1 {v20.16b-v23.16b}, [x0], #64\n"
        "st1 {v24.16b-v27.16b}, [x0], #64\n st1 {v28.16b-v31.16b}, [x0], #64\n"
        "ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n ldp x25, x26, [sp, #64]\n"
        "ldp x27, x28, [sp, #80]\n ldp d8, d9, [sp, #96]\n ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n"
        "ldp d14, d15, [sp, #144]\n ldp x29, x30, [sp], #160\n ret\n"
        ".globl tramp_end\ntramp_end:\n");

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint64_t rval(void) {  // values with edge cases: 0, all ones, sign bits, small numbers
	switch (rnd() % 8) {
	case 0: return 0;
	case 1: return ~0ull;
	case 2: return 1ull << (rnd() % 64);
	case 3: return rnd() % 64;
	case 4: return 0x80000000u + rnd() % 3 - 1;
	default: return rnd();
	}
}

#define MEM 16384
static unsigned char mem[3 * MEM] __attribute__((aligned(64)));  // base registers point into the middle third
static unsigned char memsave[3 * MEM];

static uint32_t *code;  // RWX copy of tramp
static int m_ok(uint64_t a, unsigned long n) { return a >= (uint64_t)mem && a + n <= (uint64_t)mem + sizeof mem; }
static int m_fetch(void *c, uint64_t pc, uint32_t *w) { (void)c; *w = *(const uint32_t *)pc; return 1; }
static int m_load(void *c, uint64_t a, void *d, unsigned long n) {
	(void)c;
	if (!m_ok(a, n) && !(a >= (uint64_t)code && a + n <= (uint64_t)code + 32768)) return 0;  // + literals in the code
	memcpy(d, (void *)a, n);
	return 1;
}
static int m_store(void *c, uint64_t a, const void *s, unsigned long n) { (void)c; if (!m_ok(a, n)) return 0; memcpy((void *)a, s, n); return 1; }
static const struct emu_mem M = {m_fetch, m_load, m_store, 0};

static uint32_t *slot;
static unsigned long tested, skipped;
static int fails;

static void sync_code(void *p, unsigned long n) {
	uint64_t ctr, a = (uint64_t)p, e = a + n;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uint64_t dl = 4u << (ctr >> 16 & 15), il = 4u << (ctr & 15);
	for (uint64_t q = a & ~(dl - 1); q < e; q += dl) __asm__ volatile("dc cvau, %0" ::"r"(q) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
	for (uint64_t q = a & ~(il - 1); q < e; q += il) __asm__ volatile("ic ivau, %0" ::"r"(q) : "memory");
	__asm__ volatile("dsb ish\n isb" ::: "memory");
}

// One instruction: jitemu on a copy of s, then the CPU; compare. Skipped if jitemu declines it.
static volatile uint32_t cur;  // the instruction the CPU is running (for the SIGILL/SIGSEGV report)
static void on_sig(int sig) { out(sig == 4 ? "FAIL jitemu: SIGILL on " : "FAIL jitemu: fault on "); hex(cur); out(" (jitemu ran it)\n"); quit(1); }

static void run(uint32_t w, struct st *s) {
	struct st e = *s, n = *s;
	struct emu_cpu c = {.pc = (uint64_t)slot, .v = e.v, .nzcv = (uint32_t)(s->nzcv >> 28)};
	for (int i = 0; i < 29; i++) c.x[i] = s->x[i];
	c.sp = 0x5a5a5a5a5a5a5a50ull;
	*slot = w;  // before jitemu: literal loads may read it
	sync_code(slot, 4);
	int memop = (w >> 25 & 5) == 4 || (w & 0xFFFFFFE0u) == 0xD50B7420u;  // loads/stores, dc zva: snapshot mem
	if (memop) memcpy(memsave, mem, sizeof mem);
	if (!emu_step(&c, &M, w)) { skipped++; return; }
	static unsigned char emem[3 * MEM];
	if (memop) { memcpy(emem, mem, sizeof mem); memcpy(mem, memsave, sizeof mem); }
	void (*f)(struct st *) = (void (*)(struct st *))(void *)code;
	n.nzcv = s->nzcv;
	cur = w;
	f(&n);
	tested++;
	int bad = memop && memcmp(mem, emem, sizeof mem) != 0;
	for (int i = 0; i < 29; i++) bad |= c.x[i] != n.x[i];
	bad |= (c.nzcv << 28) != (uint32_t)n.nzcv;
	bad |= memcmp(e.v, n.v, sizeof n.v) != 0;
	bad |= (c.pc == (uint64_t)slot + 4) != (n.marker == 1);
	bad |= c.pc != (uint64_t)slot + 4 && c.pc != (uint64_t)slot + 8;
	bad |= c.sp != 0x5a5a5a5a5a5a5a50ull;
	if (bad && fails++ < 20) {
		out("FAIL jitemu: insn "); hex(w); out("\n");
		for (int i = 0; i < 29; i++) if (c.x[i] != n.x[i]) { out("  x"); char d[3] = {(char)('0' + i / 10), (char)('0' + i % 10), 0}; out(d); out(" emu "); hex(c.x[i]); out(" cpu "); hex(n.x[i]); out(" in "); hex(s->x[i]); out("\n"); }
		if ((c.nzcv << 28) != (uint32_t)n.nzcv) { out("  nzcv emu "); hex(c.nzcv); out(" cpu "); hex(n.nzcv >> 28); out("\n"); }
		if (memcmp(e.v, n.v, sizeof n.v)) out("  v registers differ\n");
		if (memop && memcmp(mem, emem, sizeof mem)) out("  memory differs\n");
		if ((c.pc == (uint64_t)slot + 4) != (n.marker == 1)) { out("  pc emu +"); hex(c.pc - (uint64_t)slot); out(" cpu marker "); hex(n.marker); out("\n"); }
	}
}

static uint32_t reg(int zr) { uint32_t r = (uint32_t)(rnd() % (zr ? 30 : 29)); return r == 29 ? 31 : r; }  // x0-x28 (+ zr)

static void fill(struct st *s) {
	for (int i = 0; i < 29; i++) s->x[i] = rval();
	s->nzcv = (rnd() & 15) << 28;
	for (int i = 0; i < 32; i++) for (int k = 0; k < 16; k++) s->v[i][k] = (unsigned char)rnd();
}

int main(void) {
	unsigned long len = (unsigned long)((const char *)tramp_end - (const char *)tramp);
	code = (uint32_t *)sys6(222, 0, 32768, 7, 0x22, -1, 0);  // mmap rwx, private anonymous
	if ((long)code < 0) { out("FAIL jitemu: mmap rwx\n"); quit(1); }
	memcpy(code, (const void *)tramp, len);
	for (int sig = 4; sig <= 11; sig += 7) {  // SIGILL, SIGSEGV: report the instruction
		struct { void (*h)(int); unsigned long flags, restorer, mask; } sa = {on_sig, 0x40000000ul /* SA_NODEFER */, 0, 0};
		sys6(134, sig, (long)&sa, 0, 8, 0, 0);
	}
	// the slot on its own page (qemu retranslates only that page when it changes): b there, the instruction, the
	// marker, b back past the trampoline's own marker
	uint32_t *ts = code + (tramp_slot - (const uint32_t *)(const void *)tramp);
	slot = code + 16384 / 4;
	ts[0] = 0x14000000u | (uint32_t)((slot - ts) & 0x3ffffff);
	slot[1] = 0xD280003Du;  // mov x29, #1
	slot[2] = 0x14000000u | (uint32_t)((ts + 2 - (slot + 2)) & 0x3ffffff);
	sync_code(code, 32768);
	for (unsigned long i = 0; i < sizeof mem; i++) mem[i] = (unsigned char)rnd();
	struct st s;
	// data processing: random words forced into each class; registers x0-x28 or zr (sp forms excluded)
	static const struct { uint32_t mask, val; int rn_sp, rd_sp; } dp[] = {
		{0x1F000000u, 0x10000000u, 0, 0},  // adr, adrp
		{0x1F800000u, 0x11000000u, 1, 1},  // add/sub immediate (Rn, and Rd without S, are sp)
		{0x1F800000u, 0x12000000u, 0, 1},  // logical immediate (Rd is sp without S)
		{0x1F800000u, 0x12800000u, 0, 0},  // move wide
		{0x1F800000u, 0x13000000u, 0, 0},  // bitfield
		{0x1F800000u, 0x13800000u, 0, 0},  // extr
		{0x1F000000u, 0x0A000000u, 0, 0},  // logical shifted
		{0x1F200000u, 0x0B000000u, 0, 0},  // add/sub shifted
		{0x1FE00000u, 0x0B200000u, 1, 1},  // add/sub extended
		{0x1FE0FC00u, 0x1A000000u, 0, 0},  // adc/sbc
		{0x1FE00000u, 0x1A400000u, 0, 0},  // ccmp/ccmn
		{0x1FE00000u, 0x1A800000u, 0, 0},  // csel family
		{0x5FE00000u, 0x1AC00000u, 0, 0},  // 2 source
		{0x5FFF0000u, 0x5AC00000u, 0, 0},  // 1 source
		{0x1F000000u, 0x1B000000u, 0, 0},  // 3 source
	};
	for (unsigned k = 0; k < sizeof dp / sizeof *dp; k++)
		for (int i = 0; i < 4000; i++) {
			uint32_t w = ((uint32_t)rnd() & ~dp[k].mask) | dp[k].val;
			w = (w & ~31u) | (dp[k].rd_sp ? reg(0) : reg(1));
			w = (w & ~(31u << 5)) | (dp[k].rn_sp ? reg(0) : reg(1)) << 5;
			if (k >= 5) w = (w & ~(31u << 16)) | reg(1) << 16;  // Rm
			if (k == 14) w = (w & ~(31u << 10)) | reg(1) << 10;  // Ra
			fill(&s);
			run(w, &s);
		}
	// loads and stores: base x20 -> the middle of mem, offset register x21 small, data registers random
	static const struct { uint32_t mask, val; } ls[] = {
		{0x3B000000u, 0x39000000u},  // unsigned offset
		{0x3B200000u, 0x38000000u},  // unscaled, post, unprivileged, pre
		{0x3B200C00u, 0x38200800u},  // register offset
		{0x3A000000u, 0x28000000u},  // pairs
		{0x3B000000u, 0x18000000u},  // literal
	};
	for (unsigned k = 0; k < sizeof ls / sizeof *ls; k++)
		for (int i = 0; i < 6000; i++) {
			uint32_t w = ((uint32_t)rnd() & ~ls[k].mask) | ls[k].val, rt = reg(1), rt2 = reg(1);
			while (rt == 20 || rt == 21) rt = reg(1);
			while (rt2 == 20 || rt2 == 21 || rt2 == rt) rt2 = reg(1);
			w = (w & ~0x7FFFu) | 20u << 5 | rt;
			if (k == 3) w = (w & ~(31u << 10)) | rt2 << 10;
			if (k == 2) w = (w & ~(31u << 16)) | 21u << 16;
			if (k == 4) w = (w & 0xFF00001Fu) | ((uint32_t)rnd() % 64) << 5;  // a literal in the trampoline
			if (k == 0 && rnd() % 4) w = (w & ~(0xFFFu << 10)) | ((uint32_t)rnd() % 256) << 10;  // mostly in mem
			fill(&s);
			s.x[20] = (uint64_t)mem + MEM + (rnd() % 256) * 16 + (rnd() % 2 ? 0 : rnd() % 16);
			s.x[21] = rnd() % 512;
			run(w, &s);
		}
	// branches to +8 (taken: the marker stays 0)
	for (int i = 0; i < 4000; i++) {
		uint32_t w;
		switch (i % 3) {
		case 0: w = 0x54000040u | ((uint32_t)rnd() & 15); break;                              // b.cond .+8
		case 1: w = ((uint32_t)rnd() & 0x81000000u) | 0x34000040u | reg(0); break;            // cbz/cbnz .+8
		default: w = ((uint32_t)rnd() & 0x81F80000u) | 0x36000040u | reg(0); break;           // tbz/tbnz .+8
		}
		fill(&s);
		if (rnd() % 2) s.x[w & 31] = rnd() % 2;
		run(w, &s);
	}
	static const uint32_t fixed[] = {
		0xD503201Fu, 0xD5033BBFu, 0xD5033B9Fu, 0xD5033FDFu, 0xD53B4203u, 0xD51B4204u,  // nop dmb dsb isb mrs/msr nzcv
		0xD50B7420u | 20u, 0xF9800280u,                                                 // dc zva, x20; prfm [x20]
	};
	uint64_t dczid;
	__asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
	for (unsigned k = 0; k < sizeof fixed / sizeof *fixed; k++) {
		if (k == 6 && (dczid & 31) != 4) { out("jitemu: dc zva skipped (block is not 64 bytes here)\n"); continue; }
		fill(&s);
		s.x[20] = (uint64_t)mem + MEM + (rnd() % 256) * 64;
		run(fixed[k], &s);
	}
	if (fails) quit(1);
	if (tested < 40000) { out("FAIL jitemu: only "); dec(tested); out(" tested\n"); quit(1); }
	out("jitemu ok "); dec(tested); out(" tested, "); dec(skipped); out(" declined\n");
	quit(0);
}
