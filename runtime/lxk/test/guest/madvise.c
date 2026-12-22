// madvise(MADV_DONTNEED) on private anonymous memory: the pages read as zero afterwards (Linux semantics Go's
// heap scavenger relies on); shared memory keeps its data.
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

int main(void) {
	size_t n = 4 << 16;
	unsigned char *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	unsigned char *s = mmap(0, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED || s == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	memset(p, 0xab, n);
	memset(s, 0xcd, n);
	if (madvise(p + n / 4, n / 2, MADV_DONTNEED) || madvise(s, n, MADV_DONTNEED)) { puts("FAIL madvise"); return 1; }
	for (size_t i = 0; i < n; i++) {
		unsigned char want = i >= n / 4 && i < 3 * n / 4 ? 0 : 0xab;
		if (p[i] != want) { printf("FAIL private byte %zu = %#x\n", i, p[i]); return 1; }
		if (s[i] != 0xcd) { printf("FAIL shared byte %zu = %#x\n", i, s[i]); return 1; }
	}
	p[n / 2] = 1;  // still writable
	puts("madvise ok");
	return 0;
}
