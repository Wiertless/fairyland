// lxconv_patch_jit off-device (any Linux host): the JIT window simulated by a memfd mapped twice, a writable view
// (lxk's alias) and a read-only one standing in for the executable addresses. Checks the patched words and stubs;
// running them is runtime/lxk/test/guest/jit.c's job (lxk on macOS CI, the iPad).
#define _GNU_SOURCE
#include "../lxconv.h"
#include "../../../runtime/include/lx_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 16384
#define POOL_WORDS 64
static int fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL jitpatch: " __VA_ARGS__); printf("\n"); fail = 1; } } while (0)

static uint64_t b_target(uint32_t w, uint64_t at) {  // -1 if w is not `b`
	if ((w & 0xFC000000u) != 0x14000000u) return (uint64_t)-1;
	return at + (uint64_t)((int64_t)((uint64_t)(w & 0x3ffffff) << 38) >> 36);
}

int main(void) {
	int fd = memfd_create("jitwin", 0);
	if (fd < 0 || ftruncate(fd, 2 * PG)) { perror("memfd"); return 1; }
	uint32_t *rw = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	uint32_t *x = mmap(NULL, 2 * PG, PROT_READ, MAP_SHARED, fd, 0);  // the "RX" view
	if (rw == MAP_FAILED || x == MAP_FAILED) { perror("mmap"); return 1; }
	uint64_t va = (uint64_t)x;
	struct lxconv_stubkey keys[64] = {0};
	struct lxconv_stubpool pool = {.rw = rw + PG / 4, .va = va + PG, .cap = POOL_WORDS, .target = LX_TARGET_IOS,
	                               .keys = keys, .nkeys = 64};
	const uint32_t code[] = {
		0xD2801588u,  // mov x8, #172
		0xD4000001u,  // svc #0
		0xD53BD040u,  // mrs x0, tpidr_el0
		0xD51BD043u,  // msr tpidr_el0, x3
		0x12345678u,  // data
		0xD53BD052u,  // mrs x18, tpidr_el0
		0xD4000021u,  // svc #1: not a Linux syscall, left alone
		0xD65F03C0u,  // ret
	};
	memcpy(rw, code, sizeof code);
	int n = lxconv_patch_jit(rw, va, sizeof code / 4, &pool);
	CHECK(n == 4, "patched %d sites, want 4", n);
	int site[4] = {1, 2, 3, 5};
	for (int i = 0; i < 4; i++) {
		uint64_t at = va + 4 * (uint64_t)site[i], t = b_target(x[site[i]], at);
		CHECK(t >= pool.va && t < pool.va + 4 * pool.used, "site %d: %08x is not a branch into the pool", site[i], x[site[i]]);
		// every stub ends in `b site+4`
		uint64_t end = 0;
		for (uint64_t a = t; a < pool.va + 4 * pool.used && !end; a += 4)
			if (b_target(x[(a - va) / 4], a) == at + 4) end = a;
		CHECK(end, "site %d: stub has no branch back to site+4", site[i]);
	}
	CHECK(x[0] == code[0] && x[4] == code[4] && x[6] == code[6] && x[7] == code[7], "non-sites changed");
	// svc stub, ios target: stp x16, x30, [sp, #-16]!; mrs x16, tpidrro_el0; ldr x16, [x16, #TSD]; ldr x30, [x16, #16]; blr x30
	uint32_t *s = x + (b_target(x[1], va + 4) - va) / 4;
	CHECK(s[0] == 0xA9BF7BF0u && s[1] == 0xD53BD070u && s[3] == 0xF9400A1Eu && s[4] == 0xD63F03C0u,
	      "svc stub %08x %08x %08x %08x %08x", s[0], s[1], s[2], s[3], s[4]);

	// rewritten in place: same word at the same site -> same stub; a new word -> a new stub
	size_t used = pool.used;
	uint64_t old = b_target(x[1], va + 4);
	rw[1] = 0xD4000001u;
	n = lxconv_patch_jit(rw, va, sizeof code / 4, &pool);
	CHECK(n == 1 && pool.used == used && b_target(x[1], va + 4) == old, "re-patch: %d sites, used %zu -> %zu", n, used, pool.used);
	rw[1] = 0xD53BD041u;  // mrs x1, tpidr_el0
	n = lxconv_patch_jit(rw, va, 2, &pool);
	CHECK(n == 1 && pool.used > used && b_target(x[1], va + 4) != old, "new word at a site: %d, used %zu", n, pool.used);

	// pool full -> -1
	for (int i = 0; i < 64; i++) rw[16 + i] = 0xD4000001u;
	n = lxconv_patch_jit(rw + 16, va + 64, 64, &pool);
	CHECK(n == -1, "full pool: %d, want -1", n);
	// out of branch range -> -1, nothing written
	pool.va = va + (200ull << 20);
	rw[100] = 0xD4000001u;
	n = lxconv_patch_jit(rw + 100, va + 400, 1, &pool);
	CHECK(n == -1 && x[100] == 0xD4000001u, "out of range: %d", n);
	if (!fail) printf("PASS jitpatch\n");
	return fail;
}
