// Guest address space: one PROT_NONE reservation (the arena) per host process; every guest mapping is placed
// inside it with MAP_FIXED and recorded. fork (M4) rebuilds the same layout at the same addresses in a fresh
// process: anon/private memory from a copy, code from the same signed wrappers, shared memory from its fd.
// Unmapped ranges go back to PROT_NONE so nothing else (host malloc, dyld) can land in the arena.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 0x4000ull
#define TRUNC(x) ((x) & ~(PG - 1))
#define ROUND(x) (((x) + PG - 1) & ~(PG - 1))

uint64_t lx_arena_lo, lx_arena_hi;
struct lx_vma *lx_vmas;
int lx_nvma;
static int cap;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// Reserves the arena. want != 0: exactly there (fork child). [VERIFY] how much VA an iOS app/extension may
// reserve without the extended-virtual-addressing entitlement: we try 16 GiB, then halve down to 1 GiB.
int lx_vm_init(uint64_t want, uint64_t want_size) {
	if (lx_arena_lo) return want && want != lx_arena_lo ? -1 : 0;
	for (uint64_t sz = want ? want_size : 16ull << 30; sz >= (1ull << 30); sz >>= 1) {
		// a hint, never MAP_FIXED: in a fork child the range must be free, not taken from whatever is there
		void *p = mmap((void *)want, sz, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p != MAP_FAILED && want && p != (void *)want) { munmap(p, sz); return -1; }
		if (p == MAP_FAILED) { if (want) return -1; continue; }
		lx_arena_lo = (uint64_t)p;
		lx_arena_hi = lx_arena_lo + sz;
		LOG("[lxk] arena %#llx-%#llx (%llu MiB)", (unsigned long long)lx_arena_lo, (unsigned long long)lx_arena_hi,
		    (unsigned long long)(sz >> 20));
		return 0;
	}
	return -1;
}

static void vma_free(struct lx_vma *v) {
	if (v->fd >= 0) close(v->fd);
	free(v->path);
}

// Removes [s,e) from the records, splitting at the edges. Caller holds lock.
static int carve(uint64_t s, uint64_t e) {
	for (int i = 0; i < lx_nvma; i++) {
		struct lx_vma *v = &lx_vmas[i];
		if (v->end <= s || v->start >= e) continue;
		if (v->start < s && v->end > e) {  // split in two
			if (lx_nvma == cap) {
				int nc = cap ? cap * 2 : 256;
				struct lx_vma *n = realloc(lx_vmas, sizeof *n * (size_t)nc);
				if (!n) return -12;
				lx_vmas = n; cap = nc; v = &lx_vmas[i];
			}
			memmove(v + 1, v, sizeof *v * (size_t)(lx_nvma - i));
			lx_nvma++;
			struct lx_vma *hi = v + 1;
			hi->start = e;
			hi->off += (int64_t)(e - v->start);
			hi->fd = v->fd >= 0 ? fcntl(v->fd, F_DUPFD_CLOEXEC, 3) : -1;
			hi->path = v->path ? strdup(v->path) : NULL;
			v->end = s;
			return 0;
		}
		if (v->start < s) { v->end = s; continue; }
		if (v->end > e) { v->off += (int64_t)(e - v->start); v->start = e; continue; }
		vma_free(v);
		memmove(v, v + 1, sizeof *v * (size_t)(lx_nvma - i - 1));
		lx_nvma--;
		i--;
	}
	return 0;
}

static int insert(const struct lx_vma *nv) {  // caller holds lock; [start,end) already carved
	if (lx_nvma == cap) {
		int nc = cap ? cap * 2 : 256;
		struct lx_vma *n = realloc(lx_vmas, sizeof *n * (size_t)nc);
		if (!n) return -12;
		lx_vmas = n; cap = nc;
	}
	int i = 0;
	while (i < lx_nvma && lx_vmas[i].start < nv->start) i++;
	memmove(&lx_vmas[i + 1], &lx_vmas[i], sizeof *lx_vmas * (size_t)(lx_nvma - i));
	lx_vmas[i] = *nv;
	lx_nvma++;
	return 0;
}

// iOS: a signed code mapping cannot be replaced (MAP_FIXED over it -> EACCES) and munmap leaves its range
// occupied (returns 0, but neither a hint nor MAP_FIXED gets the range back; iPadOS 27). So code ranges, once
// unmapped, stay as LX_VMA_DEAD records that the allocator skips. [VERIFY] whether this is XNU's permanent-entry
// rule for executable mappings; on macOS the range does come back, but we treat it the same way everywhere.
static int kill_exec(uint64_t s, uint64_t e) {  // caller holds lock; call after carve(s, e)
	return insert(&(struct lx_vma){.start = s, .end = e, .kind = LX_VMA_DEAD, .fd = -1});
}

static int has_exec(uint64_t s, uint64_t e) {
	for (int i = 0; i < lx_nvma; i++)
		if ((lx_vmas[i].kind == LX_VMA_EXEC || lx_vmas[i].kind == LX_VMA_DEAD) && lx_vmas[i].start < e && lx_vmas[i].end > s)
			return 1;
	return 0;
}

// Unmaps [s,e): code pieces become dead ranges, the rest goes back to reservation.
static int unmap_range(uint64_t s, uint64_t e) {
	uint64_t (*dead)[2] = malloc(sizeof *dead * (size_t)(lx_nvma + 1));
	int nd = 0;
	if (!dead) return -12;
	for (int i = 0; i < lx_nvma; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if ((v->kind != LX_VMA_EXEC && v->kind != LX_VMA_DEAD) || v->end <= s || v->start >= e) continue;
		dead[nd][0] = v->start > s ? v->start : s;
		dead[nd][1] = v->end < e ? v->end : e;
		nd++;
	}
	// reservation over everything that is not code (MAP_FIXED over code would fail with EACCES)
	uint64_t cur = s;
	for (int k = 0; k <= nd; k++) {
		uint64_t stop = k < nd ? dead[k][0] : e;
		if (stop > cur) mmap((void *)cur, stop - cur, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
		if (k < nd) { munmap((void *)dead[k][0], dead[k][1] - dead[k][0]); cur = dead[k][1]; }
	}
	int r = carve(s, e);
	for (int k = 0; k < nd && !r; k++) r = kill_exec(dead[k][0], dead[k][1]);
	free(dead);
	return r;
}

static int range_free(uint64_t s, uint64_t e) {
	if (s < lx_arena_lo || e > lx_arena_hi || e <= s) return 0;
	for (int i = 0; i < lx_nvma; i++) if (lx_vmas[i].start < e && lx_vmas[i].end > s) return 0;
	return 1;
}

// Highest free gap of len bytes (Linux maps top-down). 0 = none.
static uint64_t find(uint64_t len) {
	uint64_t top = lx_arena_hi;
	for (int i = lx_nvma - 1; i >= -1; i--) {
		uint64_t bot = i >= 0 ? lx_vmas[i].end : lx_arena_lo;
		if (top >= bot + len) return top - len;
		if (i >= 0) top = lx_vmas[i].start;
	}
	return 0;
}

long lx_vm_map(uint64_t addr, uint64_t len, int prot, int shared, int fd, int64_t off, int fixed, int kind,
               const char *path) {
	if (!len) return -22;
	if (len > lx_arena_hi - lx_arena_lo) return -12;  // also keeps ROUND() from wrapping
	len = ROUND(len);
	if (fixed && (addr & (PG - 1))) return -22;
	pthread_mutex_lock(&lock);
	if (!fixed) addr = addr && range_free(TRUNC(addr), TRUNC(addr) + len) ? TRUNC(addr) : find(len);
	if (!addr || addr < lx_arena_lo || addr + len > lx_arena_hi) {
		LOG("[lxk] vm: no room for %#llx bytes (hint %#llx fixed %d, %d mappings)", (unsigned long long)len,
		    (unsigned long long)addr, fixed, lx_nvma);
		pthread_mutex_unlock(&lock);
		return -12;  // shortcut: guest mappings only inside the arena (MAP_FIXED outside it is refused)
	}
	if (has_exec(addr, addr + len)) {  // see kill_exec
		LOG("[lxk] vm: MAP_FIXED over code at %#llx refused", (unsigned long long)addr);
		pthread_mutex_unlock(&lock);
		return -12;
	}
	int flags = MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE) | (fd < 0 ? MAP_ANON : 0);
	void *p = mmap((void *)addr, len, prot, flags, fd, (off_t)off);
	if (p == MAP_FAILED) {
		int e = errno;
		LOG("[lxk] vm: mmap %#llx+%#llx prot %d fd %d: %s", (unsigned long long)addr, (unsigned long long)len, prot, fd,
		    strerror(e));
		pthread_mutex_unlock(&lock);
		return lx_err(e);
	}
	struct lx_vma v = {.start = addr, .end = addr + len, .prot = prot, .kind = kind, .off = off, .fd = -1, .file = fd >= 0};
	if (kind == LX_VMA_SHARED) {
		if (fd >= 0) v.fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	}
	if (path) v.path = strdup(path);
	int e = carve(v.start, v.end);
	if (!e) e = insert(&v);
	pthread_mutex_unlock(&lock);
	return e ? e : (long)addr;
}

long lx_vm_unmap(uint64_t addr, uint64_t len) {
	if ((addr & (PG - 1)) || !len || addr + len < addr || addr + len > -PG) return -22;
	uint64_t e = ROUND(addr + len);
	if (addr < lx_arena_lo) addr = lx_arena_lo;  // only the part inside the arena is the guest's
	if (e > lx_arena_hi) e = lx_arena_hi;
	if (addr >= e) return 0;
	pthread_mutex_lock(&lock);
	int r = unmap_range(addr, e);
	pthread_mutex_unlock(&lock);
	return r;
}

// True if [s,e) is entirely covered by live records. Caller holds lock.
static int covered(uint64_t s, uint64_t e) {
	uint64_t cur = s;
	for (int i = 0; i < lx_nvma && cur < e; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if (v->end <= cur) continue;
		if (v->start > cur || v->kind == LX_VMA_DEAD) return 0;
		cur = v->end;
	}
	return cur >= e;
}

int lx_vm_covered(uint64_t s, uint64_t e) {
	pthread_mutex_lock(&lock);
	int r = covered(s, e);
	pthread_mutex_unlock(&lock);
	return r;
}

int lx_vm_overlaps(uint64_t s, uint64_t e) {
	pthread_mutex_lock(&lock);
	int r = !range_free(s, e);
	pthread_mutex_unlock(&lock);
	return r;
}

// madvise(MADV_DONTNEED) on private anonymous memory: pages read back as zero.
long lx_vm_zero(uint64_t s, uint64_t e) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < lx_nvma; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if (v->kind != LX_VMA_ANON || v->file || v->end <= s || v->start >= e) continue;
		uint64_t a = v->start > s ? v->start : s, b = v->end < e ? v->end : e;
		if (v->prot) mmap((void *)a, b - a, v->prot, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
		// PROT_NONE ranges hold no readable data to drop; the reservation stays as is
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

// mremap (Linux flags: MAYMOVE 1, FIXED 2, DONTUNMAP 4). Only private anonymous, non-code mappings can move.
// shortcut: not atomic against other threads' mmap/munmap; file-backed private tails read as zero.
long lx_vm_remap(uint64_t old, uint64_t olen, uint64_t nlen, int flags, uint64_t naddr) {
	if ((old & (PG - 1)) || !nlen || !olen || (flags & ~7) || ((flags & 2) && !(flags & 1)) ||
	    ((flags & 4) && (!(flags & 1) || nlen != olen)) || ((flags & 2) && (naddr & (PG - 1))))
		return -22;
	if (nlen > lx_arena_hi - lx_arena_lo || olen > lx_arena_hi - lx_arena_lo) return -12;
	olen = ROUND(olen); nlen = ROUND(nlen);
	pthread_mutex_lock(&lock);
	const struct lx_vma *v = NULL;
	for (int i = 0; i < lx_nvma; i++) if (old >= lx_vmas[i].start && old < lx_vmas[i].end) v = &lx_vmas[i];
	if (!v || old + olen > v->end) { pthread_mutex_unlock(&lock); return -14; }  // EFAULT
	int prot = v->prot, kind = v->kind;
	pthread_mutex_unlock(&lock);
	if (kind != LX_VMA_ANON) return -12;
	if (!(flags & 6)) {
		if (nlen == olen) return (long)old;
		if (nlen < olen) { long r = lx_vm_unmap(old + nlen, olen - nlen); return r ? r : (long)old; }
		// grow in place when the space after it is free
		pthread_mutex_lock(&lock);
		int fr = old + nlen <= lx_arena_hi && range_free(old + olen, old + nlen);
		pthread_mutex_unlock(&lock);
		if (fr) {
			long r = lx_vm_map(old + olen, nlen - olen, prot, 0, -1, 0, 1, LX_VMA_ANON, NULL);
			return r < 0 ? r : (long)old;
		}
		if (!(flags & 1)) return -12;
	}
	uint64_t dst;
	if (flags & 2) {
		if (naddr < old + olen && old < naddr + nlen) return -22;  // overlaps the old range
		dst = naddr;
	} else {
		pthread_mutex_lock(&lock);
		dst = find(nlen);
		pthread_mutex_unlock(&lock);
		if (!dst) return -12;
	}
	long r = lx_vm_map(dst, nlen, prot | PROT_READ | PROT_WRITE, 0, -1, 0, 1, LX_VMA_ANON, NULL);
	if (r < 0) return r;
	memcpy((void *)dst, (void *)old, olen < nlen ? olen : nlen);
	if (prot != (prot | PROT_READ | PROT_WRITE)) lx_vm_protect(dst, nlen, prot);
	if (flags & 4) mmap((void *)old, olen, prot, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
	else lx_vm_unmap(old, olen);
	return (long)dst;
}

long lx_vm_protect(uint64_t addr, uint64_t len, int prot) {
	if (addr & (PG - 1)) return -22;
	if (!len) return 0;
	if (addr + len < addr || addr + len > -PG) return -12;
	uint64_t e = ROUND(addr + len);
	pthread_mutex_lock(&lock);
	if (!covered(addr, e)) { pthread_mutex_unlock(&lock); return -12; }  // ENOMEM: a hole (or dead code range) inside
	if (mprotect((void *)addr, e - addr, prot)) { int er = errno; pthread_mutex_unlock(&lock); return lx_err(er); }
	// split records at the edges, then set prot inside
	for (int i = 0; i < lx_nvma; i++) {
		struct lx_vma v = lx_vmas[i];
		if (v.end <= addr || v.start >= e || (v.start >= addr && v.end <= e)) continue;
		uint64_t cut = v.start < addr ? addr : e;
		struct lx_vma hi = v;
		hi.start = cut;
		hi.off += (int64_t)(cut - v.start);
		hi.fd = v.fd >= 0 ? fcntl(v.fd, F_DUPFD_CLOEXEC, 3) : -1;
		hi.path = v.path ? strdup(v.path) : NULL;
		lx_vmas[i].end = cut;
		if (insert(&hi)) break;
	}
	for (int i = 0; i < lx_nvma; i++)
		if (lx_vmas[i].start >= addr && lx_vmas[i].end <= e) lx_vmas[i].prot = prot;
	pthread_mutex_unlock(&lock);
	return 0;
}

// Drops every guest mapping except [keep_lo, keep_hi) (the stack lxk is running on during execve).
// Drops every guest mapping except [keep_lo, keep_hi) (the stack lxk is running on during execve).
void lx_vm_reset(uint64_t keep_lo, uint64_t keep_hi) {
	pthread_mutex_lock(&lock);
	if (keep_hi > keep_lo) {
		if (keep_lo > lx_arena_lo) unmap_range(lx_arena_lo, keep_lo);
		if (keep_hi < lx_arena_hi) unmap_range(keep_hi, lx_arena_hi);
	} else unmap_range(lx_arena_lo, lx_arena_hi);
	pthread_mutex_unlock(&lock);
}

void lx_vm_add_dead(uint64_t s, uint64_t e) {
	pthread_mutex_lock(&lock);
	if (!carve(s, e)) kill_exec(s, e);
	pthread_mutex_unlock(&lock);
}

const struct lx_vma *lx_vm_find(uint64_t addr) {
	for (int i = 0; i < lx_nvma; i++) if (addr >= lx_vmas[i].start && addr < lx_vmas[i].end) return &lx_vmas[i];
	return NULL;
}
