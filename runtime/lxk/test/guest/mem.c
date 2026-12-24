// lxk guest test: memory syscall semantics glibc/musl/Go/GTK rely on (errnos, NOREPLACE, mremap, madvise, maps, memfd).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); return 1; } } while (0)
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)

int main(void) {
	long pg = sysconf(_SC_PAGESIZE);
	CHECK(pg == 16384, "pagesize %ld", pg);
	char *a = mmap(0, 4 * pg, RW, ANON | MAP_NORESERVE, -1, 0);
	CHECK(a != MAP_FAILED, "mmap NORESERVE");
	CHECK(mmap(0, 0, RW, ANON, -1, 0) == MAP_FAILED && errno == EINVAL, "len 0 -> EINVAL");
	CHECK(mmap(0, pg, RW, MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == EINVAL, "no SHARED/PRIVATE -> EINVAL");
	CHECK(mmap(a + 4096, pg, RW, ANON | MAP_FIXED, -1, 0) == MAP_FAILED && errno == EINVAL, "unaligned FIXED -> EINVAL");
	CHECK(mmap(a, pg, RW, ANON | 0x100000, -1, 0) == MAP_FAILED && errno == EEXIST, "NOREPLACE over mapping -> EEXIST");
	void *h = mmap(a + pg, pg, RW, ANON | 0x100000 | MAP_FIXED, -1, 0);  // FIXED wins over NOREPLACE bit? (kernel: both set -> replace)
	(void)h;
	// NOREPLACE in a free hole works and returns exactly the hint
	char *hole = mmap(0, 2 * pg, RW, ANON, -1, 0);
	munmap(hole, 2 * pg);
	char *n = mmap(hole, 2 * pg, RW, ANON | 0x100000, -1, 0);
	CHECK(n == hole, "NOREPLACE hole %p vs %p", (void *)n, (void *)hole);
	// MAP_GROWSDOWN accepted
	char *gd = mmap(0, pg, RW, ANON | MAP_GROWSDOWN, -1, 0);
	CHECK(gd != MAP_FAILED, "GROWSDOWN");
	munmap(gd, pg);

	// munmap/mprotect/madvise alignment and holes
	CHECK(munmap(a + 4096, pg) == -1 && errno == EINVAL, "munmap 4K-aligned -> EINVAL");
	CHECK(munmap(a, 0) == -1 && errno == EINVAL, "munmap len 0 -> EINVAL");
	CHECK(syscall(SYS_mprotect, a + 4096, pg, PROT_READ) == -1 && errno == EINVAL, "mprotect unaligned -> EINVAL");
	CHECK(munmap(a + pg, pg) == 0, "punch hole");
	CHECK(mprotect(a, 3 * pg, PROT_READ) == -1 && errno == ENOMEM, "mprotect over hole -> ENOMEM");
	CHECK(madvise(a, 3 * pg, MADV_NORMAL) == -1 && errno == ENOMEM, "madvise over hole -> ENOMEM");
	CHECK(madvise(a, pg, 9999) == -1 && errno == EINVAL, "madvise bad advice -> EINVAL");
	CHECK(madvise(a + 4096, pg, MADV_NORMAL) == -1 && errno == EINVAL, "madvise unaligned -> EINVAL");
	CHECK(mprotect(a, pg, PROT_READ | PROT_EXEC) == -1 && errno == EACCES, "no anon exec");
	CHECK(munmap(a + 100 * pg, pg) == 0, "munmap of unmapped range is fine");
	// partial unmap of a 4K-rounded length: len 1 unmaps one 16K page
	strcpy(a, "x");
	CHECK(munmap(a, 1) == 0, "munmap len 1");
	CHECK(mprotect(a, pg, PROT_READ) == -1 && errno == ENOMEM, "page gone");

	// madvise
	char *m = mmap(0, 2 * pg, RW, ANON, -1, 0);
	memset(m, 7, 2 * pg);
	CHECK(madvise(m, 2 * pg, MADV_DONTNEED) == 0 && m[0] == 0 && m[2 * pg - 1] == 0, "DONTNEED zeroes anon");
	memset(m, 7, pg);
	CHECK(madvise(m, pg, MADV_FREE) == 0, "FREE");
	CHECK(madvise(m, pg, MADV_WILLNEED) == 0 && madvise(m, pg, MADV_HUGEPAGE) == 0 && madvise(m, pg, MADV_NOHUGEPAGE) == 0, "noop advice");
	CHECK(madvise(m, 0, MADV_DONTNEED) == 0, "len 0");
	// DONTNEED on shared memory keeps data
	char *sh = mmap(0, pg, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	sh[5] = 9;
	madvise(sh, pg, MADV_DONTNEED);
	CHECK(sh[5] == 9, "DONTNEED on shared anon keeps data");

	// mremap
	char *r = mmap(0, pg, RW, ANON, -1, 0);
	memset(r, 3, pg);
	char *r2 = mremap(r, pg, 4 * pg, MREMAP_MAYMOVE);
	CHECK(r2 != MAP_FAILED && r2[0] == 3 && r2[pg - 1] == 3 && r2[4 * pg - 1] == 0, "mremap grow MAYMOVE: %s", strerror(errno));
	CHECK(mremap(r2, 4 * pg, pg, 0) == r2 && r2[0] == 3, "mremap shrink");
	CHECK(mremap(r2 + 4096, pg, pg, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL, "mremap unaligned");
	CHECK(mremap(r2, pg, 0, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL, "mremap new_len 0");
	CHECK(mremap(r2, pg, pg, MREMAP_FIXED) == MAP_FAILED && errno == EINVAL, "FIXED needs MAYMOVE");
	char *want = mmap(0, 2 * pg, RW, ANON, -1, 0);
	munmap(want, 2 * pg);
	char *r3 = mremap(r2, pg, pg, MREMAP_MAYMOVE | MREMAP_FIXED, want);
	CHECK(r3 == want && r3[0] == 3, "mremap FIXED");
	char *dm = mremap(r3, pg, pg, MREMAP_MAYMOVE | 4 /* DONTUNMAP */);
	CHECK(dm != MAP_FAILED && dm != r3 && dm[0] == 3 && r3[0] == 0, "DONTUNMAP leaves zero page");
	CHECK(mremap((char *)0x10000, pg, pg, 0) == MAP_FAILED, "mremap unmapped fails");

	// brk: refusing growth must look like Linux (returns the current break)
	void *b0 = (void *)syscall(SYS_brk, 0), *b1 = (void *)syscall(SYS_brk, (char *)b0 + pg);
	CHECK((long)b0 > 4096 && (long)b0 != -12, "brk(0) = %p", b0);
	CHECK(b1 == b0 || b1 == (char *)b0 + pg, "brk grow result %p", b1);

	// mincore, msync, mlock
	unsigned char vec[2];
	CHECK(mincore(m, 2 * pg, vec) == 0 && (vec[0] & 1) && (vec[1] & 1), "mincore");
	CHECK(mincore(m + 4096, pg, vec) == -1 && errno == EINVAL, "mincore unaligned");
	CHECK(msync(m, pg, MS_SYNC) == 0, "msync");
	CHECK(msync(m, pg, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL, "msync both");
	CHECK(mlock(m, pg) == 0 && munlock(m, pg) == 0, "mlock");
	char *un = mmap(0, pg, RW, ANON, -1, 0);
	munmap(un, pg);
	CHECK(mlock(un, pg) == -1 && errno == ENOMEM, "mlock unmapped");

	// memfd + shared mapping + maps/smaps
	int fd = syscall(SYS_memfd_create, "t", 3);
	CHECK(fd >= 0, "memfd_create %s", strerror(errno));
	CHECK(ftruncate(fd, pg) == 0, "ftruncate memfd");
	char *s1 = mmap(0, pg, RW, MAP_SHARED, fd, 0), *s2 = mmap(0, pg, RW, MAP_SHARED, fd, 0);
	s1[10] = 42;
	CHECK(s1 != MAP_FAILED && s2[10] == 42, "memfd shared view");
	CHECK(fcntl(fd, 1033 /* F_ADD_SEALS */, 1) == 0, "F_ADD_SEALS");
	FILE *f = fopen("/proc/self/maps", "r");
	CHECK(f, "open maps");
	char line[512];
	int found = 0, sawsh = 0;
	while (fgets(line, sizeof line, f)) {
		unsigned long lo, hi; char perms[8];
		if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 && lo == (unsigned long)m) { found = 1; CHECK(!strncmp(perms, "rw-p", 4), "perms %s", perms); }
		if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 && lo == (unsigned long)s1) { sawsh = perms[3] == 's'; }
	}
	fclose(f);
	CHECK(found && sawsh, "maps lists mappings (%d %d)", found, sawsh);
	f = fopen("/proc/self/smaps", "r");
	CHECK(f, "open smaps");
	int ps = 0;
	while (fgets(line, sizeof line, f)) if (!strncmp(line, "KernelPageSize:", 15)) ps = atoi(line + 15);
	fclose(f);
	CHECK(ps == 16, "smaps KernelPageSize %d", ps);
	f = fopen("/proc/meminfo", "r");
	int hp = 0;
	while (f && fgets(line, sizeof line, f)) if (!strncmp(line, "Hugepagesize:", 13)) hp = 1;
	CHECK(hp, "meminfo Hugepagesize");
	// a JIT looks for memory near its code (LuaJIT: within 62 MiB): what it gets there can become executable
	uint32_t seed = 1;
	for (int i = 0; i < 64; i++) {
		seed = seed * 1103515245 + 12345;
		intptr_t code = (intptr_t)(i & 1 ? (void *)main : (void *)printf) & ~0xffffl, range = (64 << 20) - (2 << 20);
		char *hint = (char *)(code - range + (seed >> 4) % (2 * range / 65536) * 65536), *p = mmap(hint, 65536, RW, ANON, -1, 0);
		CHECK(p != MAP_FAILED, "mmap with a hint");
		if (labs((intptr_t)p - code) < range) CHECK(!mprotect(p, 65536, PROT_READ | PROT_EXEC), "memory near the code: mprotect rx: %s", strerror(errno));
		munmap(p, 65536);
	}
	puts("mem ok");
	return 0;
}
