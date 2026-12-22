// lxk JIT mode (docs/JIT.md, runtime/lxk/jit.c): a tiny JIT. Emits code with svc #0 (getpid) and mrs/msr tpidr_el0
// into RWX memory, runs it, rewrites it in place, runs it again; then the W^X style (mmap r-x, mprotect rw- to write,
// mprotect r-x to run). Then phase 3: read() into code memory, LuaJIT's mcode pattern (mmap RW with a hint near
// the binary, mprotect RX), and the cost of emitting code (one fault per run of stores, not per store: the counts
// come from lxk's LxkJit line in /proc/self/status, absent on Linux).
// Prints "jit ok" or "jit off" (anonymous PROT_EXEC refused: JIT mode off, the default).
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 16384
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

// What libgcc's __clear_cache does (the guest links no compiler runtime); ctr_el0 traps on iOS, lxk emulates it.
static void flush(uint32_t *at, size_t n) {
	uint64_t ctr, a = (uint64_t)at, e = (uint64_t)(at + n);
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uint64_t dl = 4u << (ctr >> 16 & 15), il = 4u << (ctr & 15);
	for (uint64_t p = a & ~(dl - 1); p < e; p += dl) __asm__ volatile("dc cvau, %0" ::"r"(p) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
	for (uint64_t p = a & ~(il - 1); p < e; p += il) __asm__ volatile("ic ivau, %0" ::"r"(p) : "memory");
	__asm__ volatile("dsb ish\n isb" ::: "memory");
}

static void emit(uint32_t *at, const uint32_t *code, size_t n) {
	memcpy(at, code, 4 * n);
	flush(at, n);
}

// lxk's counters (faults, stores emulated); 0 if absent (real Linux)
static int jit_stats(unsigned long long *faults, unsigned long long *stores) {
	char b[4096];
	int fd = open("/proc/self/status", O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
	if (fd >= 0) close(fd);
	if (n <= 0) return 0;
	b[n] = 0;
	char *l = strstr(b, "LxkJit:");
	return l && sscanf(l, "LxkJit: %llu faults, %llu stores", faults, stores) == 2;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

// A JIT's emitter: one instruction per call, backwards (as LuaJIT's asm does)
static __attribute__((noinline)) void emit1(uint32_t **p, uint32_t ins) { *--*p = ins; }

static uint64_t tp(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }

int main(void) {
	uint32_t *m = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) {
		if (errno == EACCES) { printf("jit off\n"); return 0; }
		printf("FAIL mmap rwx: %s\n", strerror(errno));
		return 1;
	}
	CHECK(m[0] == 0 && m[PG / 4 - 1] == 0 && m[PG / 4] == 0 && m[PG / 2 - 1] == 0, "fresh mapping not zero: %08x", m[0]);

	// getpid through a raw svc
	static const uint32_t getpid_code[] = {
		0xD2801588u,  // mov x8, #172 (getpid)
		0xD4000001u,  // svc #0
		0xD65F03C0u,  // ret
	};
	emit(m, getpid_code, 3);
	long pid = ((long (*)(void))m)();
	CHECK(pid == getpid(), "jit getpid %ld, want %d", pid, getpid());

	// tpidr_el0: read it, and write a value then put the old one back (x1 = old, x0 = argument)
	static const uint32_t tp_code[] = {
		0xD53BD041u,  // mrs x1, tpidr_el0
		0xD51BD040u,  // msr tpidr_el0, x0
		0xD53BD040u,  // mrs x0, tpidr_el0
		0xD51BD041u,  // msr tpidr_el0, x1
		0xD65F03C0u,  // ret
	};
	uint32_t *f2 = m + 64;  // same page: it is executable now, the stores switch it back to writable
	emit(f2, tp_code, 5);
	uint64_t t0 = tp(), got = ((uint64_t (*)(uint64_t))f2)(0x123456789abcull);
	CHECK(got == 0x123456789abcull && tp() == t0, "jit msr/mrs tpidr_el0: got %#llx, tp %#llx -> %#llx",
	      (unsigned long long)got, (unsigned long long)t0, (unsigned long long)tp());

	// rewritten in place: getpid + 1000, the svc at the same site; then a site moved
	static const uint32_t getpid2_code[] = {
		0xD2801588u,  // mov x8, #172
		0xD4000001u,  // svc #0
		0x910FA000u,  // add x0, x0, #1000
		0xD65F03C0u,  // ret
	};
	emit(m, getpid2_code, 4);
	pid = ((long (*)(void))m)();
	CHECK(pid == getpid() + 1000, "rewritten jit getpid+1000: %ld", pid);
	static const uint32_t getppid_code[] = {
		0xD503201Fu,  // nop
		0xD28015A8u,  // mov x8, #173 (getppid)
		0xD4000001u,  // svc #0
		0xD65F03C0u,  // ret
	};
	emit(m, getppid_code, 4);
	pid = ((long (*)(void))m)();
	CHECK(pid == getppid(), "rewritten jit getppid %ld, want %d", pid, getppid());

	// second page, running while the first one is written (two pages, independent states)
	emit(m + PG / 4, getpid_code, 3);
	emit(m, getpid2_code, 4);
	CHECK(((long (*)(void))(m + PG / 4))() == getpid() && ((long (*)(void))m)() == getpid() + 1000, "two pages");

	// W^X: r-x mapping, mprotect rw- to write, r-x to run
	uint32_t *w = mmap(NULL, PG, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(w != MAP_FAILED, "mmap r-x: %s", strerror(errno));
	if (w != MAP_FAILED) {
		CHECK(!mprotect(w, PG, PROT_READ | PROT_WRITE), "mprotect rw-: %s", strerror(errno));
		emit(w, getpid2_code, 4);
		CHECK(!mprotect(w, PG, PROT_READ | PROT_EXEC), "mprotect r-x: %s", strerror(errno));
		CHECK(((long (*)(void))w)() == getpid() + 1000, "w^x getpid");
		CHECK(!munmap(w, PG), "munmap: %s", strerror(errno));
	}
	// MAP_FIXED over the old RWX page: zero again, runnable again
	uint32_t *again = mmap(m, PG, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(again == m && m[0] == 0, "MAP_FIXED in the window: %p %08x", (void *)again, again == m ? m[0] : 0);
	emit(m, getpid_code, 3);
	CHECK(((long (*)(void))m)() == getpid(), "after MAP_FIXED");
	munmap(m, 2 * PG);

	// read() into code memory (lxk: bounce buffer, then through the alias, patched)
	uint32_t *r = mmap(NULL, PG, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int pf[2];
	CHECK(r != MAP_FAILED && !pipe(pf), "read: mmap/pipe: %s", strerror(errno));
	if (r != MAP_FAILED) {
		CHECK(write(pf[1], getpid2_code, sizeof getpid2_code) == sizeof getpid2_code, "pipe write");
		CHECK(read(pf[0], r + 8, sizeof getpid2_code) == sizeof getpid2_code, "read into rwx: %s", strerror(errno));
		flush(r + 8, 4);
		CHECK(((long (*)(void))(r + 8))() == getpid() + 1000, "read() code getpid");
		close(pf[0]); close(pf[1]);
		munmap(r, PG);
	}

	// LuaJIT's mcode area: mmap RW near the binary (a hint), write, mprotect RX, run; RW again to patch, RX again
	uintptr_t near = ((uintptr_t)(void *)main & ~(uintptr_t)0xffff) + (32u << 20);
	uint32_t *mc = mmap((void *)near, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(mc != MAP_FAILED, "mcode mmap: %s", strerror(errno));
	if (mc != MAP_FAILED) {
		emit(mc, getpid_code, 3);
		CHECK(!mprotect(mc, 4 * PG, PROT_READ | PROT_EXEC), "mcode mprotect rx: %s", strerror(errno));
		CHECK(((long (*)(void))mc)() == getpid(), "mcode getpid");
		CHECK(!mprotect(mc, 4 * PG, PROT_READ | PROT_WRITE), "mcode mprotect rw: %s", strerror(errno));
		emit(mc, getpid2_code, 4);
		CHECK(!mprotect(mc, 4 * PG, PROT_READ | PROT_EXEC), "mcode mprotect rx again: %s", strerror(errno));
		CHECK(((long (*)(void))mc)() == getpid() + 1000, "mcode patched getpid");

		// emitting code: 16384 instructions through emit1, then a 64 KiB memcpy of them; then run both
		enum { N = 4 * PG / 4 };
		unsigned long long f0 = 0, s0 = 0, f1 = 0, s1 = 0, f2 = 0, s2 = 0;
		int have = jit_stats(&f0, &s0);
		CHECK(!mprotect(mc, 4 * PG, PROT_READ | PROT_WRITE), "bench mprotect rw: %s", strerror(errno));
		double t0 = now();
		uint32_t *top = mc + N;
		emit1(&top, 0xD65F03C0u);                                   // ret
		for (int i = 0; i < N - 2; i++) emit1(&top, 0x91000400u);  // add x0, x0, #1
		emit1(&top, 0xD2800000u);                                   // mov x0, #0
		double t1 = now();
		jit_stats(&f1, &s1);
		uint32_t *copy = malloc(4 * PG), *mc2 = mc;
		if (copy) {
			memcpy(copy, mc, 4 * PG);
			mc2 = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (mc2 != MAP_FAILED) memcpy(mc2, copy, 4 * PG);
			free(copy);
		}
		double t2 = now();
		jit_stats(&f2, &s2);
		flush(mc, N);
		if (mc2 != MAP_FAILED) flush(mc2, N);
		CHECK(!mprotect(mc, 4 * PG, PROT_READ | PROT_EXEC), "bench mprotect rx: %s", strerror(errno));
		CHECK(((long (*)(void))mc)() == N - 2, "emitted code");
		CHECK(mc2 != MAP_FAILED && ((long (*)(void))mc2)() == N - 2, "copied code");
		printf("jit bench emit %d words %.1f ms, memcpy 64 KiB %.1f ms", N, (t1 - t0) * 1e3, (t2 - t1) * 1e3);
		if (have)
			printf("; lxk faults/stores: emit %llu/%llu, memcpy %llu/%llu", f1 - f0, s1 - s0, f2 - f1, s2 - s1);
		printf("\n");
		// batching: >= 50 stores per fault (a fault per store without it)
		CHECK(!have || (f1 > f0 && (s1 - s0) >= 50 * (f1 - f0) && f2 > f1 && (s2 - s1) >= 50 * (f2 - f1)),
		      "stores per fault below 50");
		if (mc2 != MAP_FAILED && mc2 != mc) munmap(mc2, 4 * PG);
		munmap(mc, 4 * PG);
	}

	if (fails) return 1;
	printf("jit ok\n");
	return 0;
}
