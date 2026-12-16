// lxk JIT mode (docs/JIT.md, runtime/lxk/jit.c): a tiny JIT. Emits code with svc #0 (getpid) and mrs/msr tpidr_el0
// into RWX memory, runs it, rewrites it in place, runs it again; then the W^X style (mmap r-x, mprotect rw- to write,
// mprotect r-x to run). Prints "jit ok" or "jit off" (anonymous PROT_EXEC refused: JIT mode off, the default).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 16384
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

// What libgcc's __clear_cache does (the guest links no compiler runtime); ctr_el0 traps on iOS, lxk emulates it.
static void emit(uint32_t *at, const uint32_t *code, size_t n) {
	memcpy(at, code, 4 * n);
	uint64_t ctr, a = (uint64_t)at, e = (uint64_t)(at + n);
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uint64_t dl = 4u << (ctr >> 16 & 15), il = 4u << (ctr & 15);
	for (uint64_t p = a & ~(dl - 1); p < e; p += dl) __asm__ volatile("dc cvau, %0" ::"r"(p) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
	for (uint64_t p = a & ~(il - 1); p < e; p += il) __asm__ volatile("ic ivau, %0" ::"r"(p) : "memory");
	__asm__ volatile("dsb ish\n isb" ::: "memory");
}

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

	if (fails) return 1;
	printf("jit ok\n");
	return 0;
}
