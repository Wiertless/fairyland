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
#include <sys/stat.h>
#include <unistd.h>

#define PG 0x4000ull
#define TRUNC(x) ((x) & ~(PG - 1))
#define ROUND(x) (((x) + PG - 1) & ~(PG - 1))

uint64_t lx_arena_lo, lx_arena_hi;
struct lx_vma *lx_vmas;
int lx_nvma;
struct lx_run *lx_img_runs;
int lx_img_nruns;
static int cap;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int dirty[64], ndirty;  // System V segments whose attachments changed (under lock): the server's counts
static void shm_touched(int shm) {
	for (int i = 0; i < ndirty; i++) if (dirty[i] == shm - 1) return;
	if (ndirty < 64) dirty[ndirty++] = shm - 1;  // shortcut: more than 64 at once (execve) keeps a stale shm_nattch
}

// Reserves the arena. want != 0: exactly there (fork child). [VERIFY] how much VA an iOS app/extension may
// reserve without the extended-virtual-addressing entitlement: we try 16 GiB, then halve down to 1 GiB.
// A fork child needs the same range free in a new process, whose malloc has already put its own ranges at random
// places below 64 GiB (macOS 26: a 16 GiB arena the kernel chose was taken in nearly every child). macOS has room
// above the GPU's reservation (up to 0x7000000000) that nothing uses. An iOS address space ends at 0xfc0000000: there
// the kernel chooses, and a host process that finds the range taken ends (lk_connect): the server starts another.
#define ARENA_HIGH 0x8000000000ull

int lx_vm_init(uint64_t want, uint64_t want_size) {
	if (lx_arena_lo) return want && want != lx_arena_lo ? -1 : 0;
	if (!want) {
		void *p = mmap((void *)ARENA_HIGH, 16ull << 30, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p != MAP_FAILED) munmap(p, 16ull << 30);
		if (p == (void *)ARENA_HIGH && !lx_vm_init(ARENA_HIGH, 16ull << 30)) return 0;
	}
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

// Recent mmap/munmap/mprotect/madvise calls, for the fault report (lx_vm_history): which call made a page what it is
static struct { char op; int prot, tid; uint64_t addr, len; long r; } hist[1024];
static unsigned nhist;
static void note(char op, uint64_t addr, uint64_t len, int prot, long r) {  // caller holds lock
	struct lx_thread *t = lx_self();
	unsigned k = nhist++ % (sizeof hist / sizeof *hist);
	hist[k].op = op; hist[k].addr = addr; hist[k].len = len; hist[k].prot = prot; hist[k].r = r;
	hist[k].tid = t ? t->tid : 0;
}
void lx_vm_history(uint64_t a) {  // logs the recorded calls that touched a's page or its neighbours
	unsigned n = nhist < sizeof hist / sizeof *hist ? nhist : sizeof hist / sizeof *hist;
	for (unsigned i = nhist - n; i != nhist; i++) {
		const __typeof__(hist[0]) *h = &hist[i % (sizeof hist / sizeof *hist)];
		uint64_t s = h->op == 'm' && h->r > 0 ? (uint64_t)h->r : h->addr;
		if ((s > a + PG || s + h->len + PG < a) && nhist - i > 40) continue;  // and the last 40 calls
		LOG("[lxk]   vm history #%u tid %d %c %#llx+%#llx prot %d = %#lx", i, h->tid, h->op, (unsigned long long)h->addr,
		    (unsigned long long)h->len, h->prot, (unsigned long)h->r);
	}
	for (int i = 0; i < lx_nvma; i++)
		if (lx_vmas[i].end + 4 * PG > a && lx_vmas[i].start < a + 4 * PG)
			LOG("[lxk]   vma %#llx-%#llx kind %d prot %d", (unsigned long long)lx_vmas[i].start,
			    (unsigned long long)lx_vmas[i].end, lx_vmas[i].kind, lx_vmas[i].prot);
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
		if (v->shm) shm_touched(v->shm);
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
// occupied (returns 0, but neither a hint nor MAP_FIXED gets the range back, not even MAP_FIXED of a signed
// file: EACCES; iPadOS 27). So code ranges, once
// unmapped, stay as LX_VMA_DEAD records that the allocator skips. [VERIFY] whether this is XNU's permanent-entry
// rule for executable mappings; on macOS the range does come back, but we treat it the same way everywhere.
// So former code is never munmapped: it stays mapped (the guest no longer sees it) and its DEAD record keeps the
// wrapper's path and offset. A later MAP_FIXED of the same wrapper bytes at the same place (a guest process whose host
// process has run another before) takes that mapping over.
static int same_wrapper(const char *a, const char *b) {  // it is named by its contents, whatever cache it is in
	const char *x = strrchr(a, '/'), *y = strrchr(b, '/');
	return !strcmp(x ? x + 1 : a, y ? y + 1 : b);
}
// What code is in [s, e), when wrapper path is to be mapped there from offset off on? 2: all of that already, 1: that or
// nothing, 0: something else
static int adopt(uint64_t s, uint64_t e, const char *path, int64_t off) {  // caller holds lock
	uint64_t at = s;  // up to here it is there
	int all = 1;
	for (int i = 0; i < lx_nvma && lx_vmas[i].start < e; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if (v->end <= s) continue;
		if (v->kind != LX_VMA_EXEC && v->kind != LX_VMA_DEAD) { all = 0; continue; }
		if (!v->path || !same_wrapper(v->path, path) || v->off - (int64_t)v->start != off - (int64_t)s) return 0;
		all &= v->start <= at;
		at = v->end;
	}
	return all && at >= e ? 2 : 1;
}

static int has_exec(uint64_t s, uint64_t e) {
	for (int i = 0; i < lx_nvma; i++)
		if ((lx_vmas[i].kind == LX_VMA_EXEC || lx_vmas[i].kind == LX_VMA_DEAD) && lx_vmas[i].start < e && lx_vmas[i].end > s)
			return 1;
	return 0;
}

// Unmaps [s,e): code pieces become dead ranges (still mapped: see adopt), the rest goes back to reservation.
static int unmap_range(uint64_t s, uint64_t e) {
	struct lx_vma *dead = malloc(sizeof *dead * (size_t)(lx_nvma + 1));
	int nd = 0;
	if (!dead) return -12;
	for (int i = 0; i < lx_nvma; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if ((v->kind != LX_VMA_EXEC && v->kind != LX_VMA_DEAD) || v->end <= s || v->start >= e) continue;
		uint64_t a = v->start > s ? v->start : s;
		dead[nd] = (struct lx_vma){.start = a, .end = v->end < e ? v->end : e, .kind = LX_VMA_DEAD, .fd = -1,
		                           .off = v->off + (int64_t)(a - v->start), .sigoff = v->sigoff,
		                           .path = v->path ? strdup(v->path) : NULL};
		if (v->kind == LX_VMA_EXEC) mprotect((void *)dead[nd].start, dead[nd].end - dead[nd].start, PROT_NONE);
		nd++;
	}
	// reservation over everything that is not code (MAP_FIXED over code would fail with EACCES)
	uint64_t cur = s;
	for (int k = 0; k <= nd; k++) {
		uint64_t stop = k < nd ? dead[k].start : e;
		if (stop > cur) mmap((void *)cur, stop - cur, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
		if (k < nd) cur = dead[k].end;
	}
	int r = carve(s, e);
	for (int k = 0; k < nd; k++) {
		if (!r) r = insert(&dead[k]);
		else free(dead[k].path);
	}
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

// Attachments of segment id here: distinct places its offset 0 was mapped at. Caller holds lock.
static int shm_count(int id) {
	int n = 0;
	for (int i = 0; i < lx_nvma; i++) {
		if (lx_vmas[i].shm != id + 1) continue;
		int j = 0;
		while (j < i && !(lx_vmas[j].shm == id + 1 && lx_vmas[j].start - (uint64_t)lx_vmas[j].off == lx_vmas[i].start - (uint64_t)lx_vmas[i].off)) j++;
		n += j == i;
	}
	return n;
}

static void shm_sync(void) {  // without lock (it makes a request to the kernel server)
	for (;;) {
		pthread_mutex_lock(&lock);
		if (!ndirty) { pthread_mutex_unlock(&lock); return; }
		int id = dirty[--ndirty], n = shm_count(id);
		pthread_mutex_unlock(&lock);
		lx_sysv_count(id, n);
	}
}

void lx_vm_lock(int on) { if (on) pthread_mutex_lock(&lock); else pthread_mutex_unlock(&lock); }

int lx_vm_has_shm(void) {
	pthread_mutex_lock(&lock);
	int r = 0;
	for (int i = 0; i < lx_nvma && !r; i++) r = lx_vmas[i].shm != 0;
	pthread_mutex_unlock(&lock);
	return r;
}

long lx_vm_shmdt(uint64_t addr) {  // every piece of the segment attached at addr
	for (int found = 0;; found = 1) {
		uint64_t s = 0, len = 0;
		pthread_mutex_lock(&lock);
		for (int i = 0; i < lx_nvma && !len; i++)
			if (lx_vmas[i].shm && lx_vmas[i].start - (uint64_t)lx_vmas[i].off == addr) s = lx_vmas[i].start, len = lx_vmas[i].end - s;
		pthread_mutex_unlock(&lock);
		if (!len) return found ? 0 : -22;
		long r = lx_vm_unmap(s, len);
		if (r) return r;
	}
}

// mmap of [s, e) but for the code that is there already, which only gets prot
static int map_around(uint64_t s, uint64_t e, int prot, int flags, int fd, int64_t off) {  // caller holds lock
	for (uint64_t at = s; at < e;) {
		uint64_t cs = e, ce = e;  // the next piece of code
		int same = 0;
		for (int i = 0; i < lx_nvma && lx_vmas[i].start < e; i++)
			if ((lx_vmas[i].kind == LX_VMA_EXEC || lx_vmas[i].kind == LX_VMA_DEAD) && lx_vmas[i].end > at) {
				cs = lx_vmas[i].start > at ? lx_vmas[i].start : at, ce = lx_vmas[i].end < e ? lx_vmas[i].end : e;
				same = lx_vmas[i].kind == LX_VMA_DEAD && !prot;
				break;
			}
		if (cs > at && mmap((void *)at, cs - at, prot, flags, fd, fd < 0 ? 0 : (off_t)off + (off_t)(at - s)) == MAP_FAILED) return -1;
		if (ce > cs && !same && mprotect((void *)cs, ce - cs, prot)) return -1;
		at = ce;
	}
	return 0;
}

static long map(uint64_t addr, uint64_t len, int prot, int shared, int fd, int64_t off, int fixed, int kind,
                const char *path, int shm) {
	if (!len) return -22;
	if (len > lx_arena_hi - lx_arena_lo) return -12;  // also keeps ROUND() from wrapping
	len = ROUND(len);
	if (fixed && (addr & (PG - 1))) return -22;
	pthread_mutex_lock(&lock);
	// Memory near the guest's code cannot be had by a hint: that half is for places, and a JIT that got some there (LuaJIT
	// asks around its own code) would only then find that it cannot make it executable, too late to do without
	if (!fixed) addr = addr >= lx_arena_lo + (lx_arena_hi - lx_arena_lo) / 2 && range_free(TRUNC(addr), TRUNC(addr) + len) ? TRUNC(addr) : find(len);
	if (!addr || addr < lx_arena_lo || addr > lx_arena_hi - len) {  // (addr + len may wrap)
		LOG("[lxk] vm: no room for %#llx bytes (hint %#llx fixed %d, %d mappings)", (unsigned long long)len,
		    (unsigned long long)addr, fixed, lx_nvma);
		pthread_mutex_unlock(&lock);
		return -12;  // shortcut: guest mappings only inside the arena (MAP_FIXED outside it is refused)
	}
	int code = kind == LX_VMA_EXEC && path ? adopt(addr, addr + len, path, off) : !has_exec(addr, addr + len);  // see unmap_range
	if (!code) LOG("[lxk] vm: MAP_FIXED over code at %#llx refused", (unsigned long long)addr);
	if (!code || (kind == LX_VMA_EXEC && fd < 0 && code < 2)) {  // (no file given: come again with it)
		pthread_mutex_unlock(&lock);
		return code ? -11 : -12;
	}
	int keep = -1;  // shared memory: its file, for mremap and for fork children to map
	if (kind == LX_VMA_SHARED && fd >= 0 && (keep = fcntl(fd, F_DUPFD_CLOEXEC, 3)) < 0) { pthread_mutex_unlock(&lock); return -12; }
	int flags = MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE) | (fd < 0 ? MAP_ANON : 0);
	if (map_around(addr, addr + len, prot, flags, fd, off)) {
		int e = errno;
		LOG("[lxk] vm: mmap %#llx+%#llx prot %d fd %d: %s", (unsigned long long)addr, (unsigned long long)len, prot, fd,
		    strerror(e));
		if (keep >= 0) close(keep);
		pthread_mutex_unlock(&lock);
		return lx_err(e);
	}
	struct lx_vma v = {.start = addr, .end = addr + len, .prot = prot, .kind = kind, .off = off, .fd = keep,
	                   .sparse = fd < 0 ? LX_SPARSE_ZERO : 0, .shm = shm};
	if (path) v.path = strdup(path);
	int e = carve(v.start, v.end);
	if (!e) e = insert(&v);
	if (shm) shm_touched(shm);
	note('m', addr, len, prot, e ? e : (long)addr);
	pthread_mutex_unlock(&lock);
	shm_sync();  // MAP_FIXED over an attachment
	return e ? e : (long)addr;
}

long lx_vm_map(uint64_t addr, uint64_t len, int prot, int shared, int fd, int64_t off, int fixed, int kind,
               const char *path) {
	return map(addr, len, prot, shared, fd, off, fixed, kind, path, 0);
}

int lx_vm_shared_writable(uint64_t dev, uint64_t ino) {
	int hit = 0;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < lx_nvma && !hit; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		struct stat st;
		hit = v->kind == LX_VMA_SHARED && !v->nowrite && v->fd >= 0 && (fcntl(v->fd, F_GETFL) & O_ACCMODE) == O_RDWR &&
		      !fstat(v->fd, &st) && (uint64_t)st.st_dev == dev && (uint64_t)st.st_ino == ino;
	}
	pthread_mutex_unlock(&lock);
	return hit;
}

void lx_vm_set_nowrite(uint64_t addr) {  // the record just mapped at addr
	pthread_mutex_lock(&lock);
	for (int i = 0; i < lx_nvma; i++) if (lx_vmas[i].start == addr) lx_vmas[i].nowrite = 1;
	pthread_mutex_unlock(&lock);
}

long lx_vm_shmat(uint64_t addr, uint64_t len, int prot, int fd, int fixed, int id) {
	long r = map(addr, len, prot, 1, fd, 0, fixed, LX_VMA_SHARED, NULL, id + 1);
	if (r >= 0 && !(prot & PROT_WRITE)) lx_vm_set_nowrite((uint64_t)r);
	return r;
}

// Maps [at, at + len), the place that a library has in every process, for its other segments to go over: its first
// segment (fd), or nothing yet. Its code, where an earlier guest left that, is the guest's again (with prot).
long lx_vm_map_at(uint64_t at, uint64_t len, int prot, int fd, const char *wrapper) {
	uint64_t e = at + ROUND(len);
	pthread_mutex_lock(&lock);
	int ok = at >= lx_arena_lo && e <= lx_arena_hi && e > at;
	for (int i = 0; ok && i < lx_nvma; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if (v->end > at && v->start < e) ok = v->kind == LX_VMA_DEAD && v->path && same_wrapper(v->path, wrapper);
	}
	if (ok) ok = !map_around(at, e, prot, MAP_FIXED | MAP_PRIVATE | (fd < 0 ? MAP_ANON : 0), fd, 0);
	for (uint64_t s = at; ok && s < e;) {  // the records: what lies between the pieces of code, and those
		int i = 0;
		while (i < lx_nvma && lx_vmas[i].end <= s) i++;
		struct lx_vma *v = i < lx_nvma && lx_vmas[i].start < e ? &lx_vmas[i] : NULL;
		if (v && v->start <= s) { v->kind = LX_VMA_EXEC, v->prot = prot, s = v->end; continue; }
		uint64_t to = v ? v->start : e;
		ok = !insert(&(struct lx_vma){.start = s, .end = to, .prot = prot, .kind = LX_VMA_ANON, .off = fd < 0 ? 0 : (int64_t)(s - at), .fd = -1,
		                              .sparse = fd < 0 ? LX_SPARSE_ZERO : 0});
		s = to;
	}
	note('m', at, e - at, prot, ok ? (long)at : -1);
	pthread_mutex_unlock(&lock);
	return ok ? (long)at : -1;
}

// Could lx_vm_map(s, e - s, ..., fixed, kind, path) succeed here (code ranges)?
int lx_vm_fits(uint64_t s, uint64_t e, int kind, const char *path, int64_t off) {
	if (s < lx_arena_lo || e > lx_arena_hi) return 0;
	pthread_mutex_lock(&lock);
	int ok = kind == LX_VMA_EXEC && path ? adopt(s, e, path, off) : !has_exec(s, e);
	pthread_mutex_unlock(&lock);
	return ok;
}

// A fork child's private memory as its parent had it: zero but for these runs of it, which are in fd
long lx_vm_map_image(uint64_t addr, uint64_t len, int prot, int fd, const struct lx_run *r, int n) {
	int whole = n == 1 && r->start == addr && r->end == addr + len;
	long a = lx_vm_map(addr, len, prot, 0, whole ? fd : -1, whole ? (int64_t)r->off : 0, 1, LX_VMA_ANON, NULL);
	for (int i = 0; a > 0 && !whole && i < n; i++)
		if (mmap((void *)r[i].start, r[i].end - r[i].start, prot, MAP_FIXED | MAP_PRIVATE, fd, (off_t)r[i].off) == MAP_FAILED) a = lx_err(errno);
	if (a <= 0 || !n) return a;
	pthread_mutex_lock(&lock);
	struct lx_vma *v = (struct lx_vma *)lx_vm_find(addr);
	v->sparse = LX_SPARSE_IMG, v->off = 0;
	pthread_mutex_unlock(&lock);
	return a;
}
void lx_vm_set_runs(struct lx_run *r, int n) { free(lx_img_runs); lx_img_runs = r, lx_img_nruns = n; }

static void runs_cut(uint64_t s, uint64_t e) {  // [s, e) is not what came from the parent any more. Caller holds lock
	for (int i = 0; i < lx_img_nruns; i++) {
		struct lx_run *r = &lx_img_runs[i];
		if (r->end <= s || r->start >= e) continue;
		if (r->start < s && r->end > e) {
			struct lx_run *n = realloc(lx_img_runs, sizeof *n * (size_t)(lx_img_nruns + 1));
			if (!n) return;  // (then a fork copies pages that are zero)
			lx_img_runs = n, r = &n[i];
			memmove(r + 1, r, sizeof *r * (size_t)(lx_img_nruns++ - i));
			r->end = s, r[1].start = e;
			return;
		}
		if (r->start < s) r->end = s;
		else if (r->end > e) r->start = e;
		else memmove(r, r + 1, sizeof *r * (size_t)(--lx_img_nruns - i)), i--;
	}
}

long lx_vm_unmap(uint64_t addr, uint64_t len) {
	if ((addr & (PG - 1)) || !len || addr + len < addr || addr + len > -PG) return -22;
	uint64_t e = ROUND(addr + len);
	if (addr < lx_arena_lo) addr = lx_arena_lo;  // only the part inside the arena is the guest's
	if (e > lx_arena_hi) e = lx_arena_hi;
	if (addr >= e) return 0;
	pthread_mutex_lock(&lock);
	int r = unmap_range(addr, e);
	note('u', addr, e - addr, 0, r);
	pthread_mutex_unlock(&lock);
	shm_sync();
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

static long remap(uint64_t old, uint64_t olen, uint64_t nlen, int flags, uint64_t naddr, int prot, int fd, int64_t off,
                  int shm);

// mremap (Linux flags: MAYMOVE 1, FIXED 2, DONTUNMAP 4). Code cannot move. Shared memory is mapped again from its
// file (no copy): past the file's end it faults, as on Linux.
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
	int prot = v->prot, kind = v->kind, shm = v->shm, nowrite = v->nowrite, fd = -1;
	int64_t off = v->off + (int64_t)(old - v->start);
	if (kind == LX_VMA_SHARED && v->fd >= 0) fd = fcntl(v->fd, F_DUPFD_CLOEXEC, 3);
	pthread_mutex_unlock(&lock);
	if (kind != LX_VMA_ANON && fd < 0) return -12;
	long res = remap(old, olen, nlen, flags, naddr, prot, fd, off, shm);
	if (fd >= 0) close(fd);
	if (res >= 0 && nowrite) lx_vm_set_nowrite((uint64_t)res);
	return res;
}

// fd >= 0: shared memory, at offset off of that file (shm: lx_vma.shm)
static long remap(uint64_t old, uint64_t olen, uint64_t nlen, int flags, uint64_t naddr, int prot, int fd, int64_t off,
                  int shm) {
	int shared = fd >= 0, kind = shared ? LX_VMA_SHARED : LX_VMA_ANON;
	if (!(flags & 6)) {
		if (nlen == olen) return (long)old;
		if (nlen < olen) { long r = lx_vm_unmap(old + nlen, olen - nlen); return r ? r : (long)old; }
		// grow in place when the space after it is free
		pthread_mutex_lock(&lock);
		int fr = old + nlen <= lx_arena_hi && range_free(old + olen, old + nlen);
		pthread_mutex_unlock(&lock);
		if (fr) {
			// shared: the whole range again in one record (the same pages), so that it can be remapped again
			long r = shared ? map(old, nlen, prot, 1, fd, off, 1, kind, NULL, shm)
			                : lx_vm_map(old + olen, nlen - olen, prot, 0, -1, 0, 1, kind, NULL);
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
	long r = shared ? map(dst, nlen, prot, 1, fd, off, 1, kind, NULL, shm)
	                : lx_vm_map(dst, nlen, prot | PROT_READ | PROT_WRITE, 0, -1, 0, 1, kind, NULL);
	if (r < 0) return r;
	if (!shared) {
		memcpy((void *)dst, (void *)old, olen < nlen ? olen : nlen);
		if (prot != (prot | PROT_READ | PROT_WRITE)) lx_vm_protect(dst, nlen, prot);
	}
	if (!(flags & 4)) lx_vm_unmap(old, olen);
	else if (!shared) mmap((void *)old, olen, prot, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);  // shared stays mapped
	return (long)dst;
}

// Records across the edges of [addr, e) are cut there. Caller holds lock.
static void split(uint64_t addr, uint64_t e) {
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
}

long lx_vm_protect(uint64_t addr, uint64_t len, int prot) {
	if (addr & (PG - 1)) return -22;
	if (!len) return 0;
	if (addr + len < addr || addr + len > -PG) return -12;
	uint64_t e = ROUND(addr + len);
	pthread_mutex_lock(&lock);
	if (!covered(addr, e)) { pthread_mutex_unlock(&lock); return -12; }  // ENOMEM: a hole (or dead code range) inside
	if (!covered(addr, e)) { pthread_mutex_unlock(&lock); return -12; }  // ENOMEM: a hole (or dead code range) inside
	for (int i = 0; i < lx_nvma && (prot & PROT_WRITE); i++)
		if (lx_vmas[i].start < e && lx_vmas[i].end > addr && lx_vmas[i].nowrite) { pthread_mutex_unlock(&lock); return -13; }
	// only signed code may run: PROT_EXEC on anything else is refused (macOS would run it: raw Linux svc on XNU)
	for (int i = 0; i < lx_nvma && (prot & PROT_EXEC); i++)
		if (lx_vmas[i].start < e && lx_vmas[i].end > addr && lx_vmas[i].kind != LX_VMA_EXEC) { pthread_mutex_unlock(&lock); return -13; }
	if (mprotect((void *)addr, e - addr, prot)) { int er = errno; pthread_mutex_unlock(&lock); return lx_err(er); }
	split(addr, e);
	for (int i = 0; i < lx_nvma; i++)
		if (lx_vmas[i].start >= addr && lx_vmas[i].end <= e) lx_vmas[i].prot = prot;
	note('p', addr, e - addr, prot, 0);
	pthread_mutex_unlock(&lock);
	return 0;
}

// Drops every guest mapping except [keep_lo, keep_hi) (the stack lxk is running on during execve).
void lx_vm_reset(uint64_t keep_lo, uint64_t keep_hi) {
	pthread_mutex_lock(&lock);
	if (keep_hi > keep_lo) {
		if (keep_lo > lx_arena_lo) unmap_range(lx_arena_lo, keep_lo);
		if (keep_hi < lx_arena_hi) unmap_range(keep_hi, lx_arena_hi);
	} else unmap_range(lx_arena_lo, lx_arena_hi);
	pthread_mutex_unlock(&lock);
	lx_jit_reset();
	shm_sync();  // execve detaches
}

// madvise(MADV_DONTNEED): a private anonymous page reads as zero afterwards (Go's heap scavenger relies on it;
// Darwin's MADV_DONTNEED keeps the data). Fresh anonymous memory replaces it, which also gives the RAM back.
long lx_vm_dontneed(uint64_t addr, uint64_t len) {
	if (addr & (PG - 1)) return -22;
	uint64_t end = addr + ROUND(len);
	if (end < addr) return -22;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < lx_nvma; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		uint64_t s = v->start > addr ? v->start : addr, e = v->end < end ? v->end : end;
		if (s >= e || v->kind != LX_VMA_ANON) continue;  // shared memory keeps its data, as on Linux
		if (v->sparse) {
			if (v->sparse == LX_SPARSE_IMG) runs_cut(s, e);
			if (mmap((void *)s, e - s, v->prot, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED)
				LOG("[lxk] madvise: remap %#llx+%#llx: %s", (unsigned long long)s, (unsigned long long)(e - s), strerror(errno));
		}
		// shortcut: private file mappings keep their data (Linux re-reads the file); add it if a guest needs it
	}
	note('d', addr, end - addr, 0, 0);
	pthread_mutex_unlock(&lock);
	return 0;
}

// FREE 8: nothing to do. REMOVE 9: a hole in shared memory, which reads as zero. WIPEONFORK 18, KEEPONFORK 19: a fork's
// child finds the memory zeroed (random generators keep their state in such: a copy would give out the same numbers)
long lx_vm_advise(uint64_t addr, uint64_t len, int adv) {
	uint64_t e = ROUND(addr + len);
	long r = 0;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < lx_nvma && !r; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if (v->start >= e || v->end <= addr) continue;
		if (adv == 9 ? v->kind != LX_VMA_SHARED : adv != 19 && (v->kind != LX_VMA_ANON || !v->sparse)) r = -22;
		else if (adv == 9 && !(v->prot & PROT_WRITE)) r = -13;
	}
	if (!r && adv >= 18) {
		split(addr, e);
		for (int i = 0; i < lx_nvma; i++) if (lx_vmas[i].start >= addr && lx_vmas[i].end <= e) lx_vmas[i].wipe = adv == 18;
	}
	pthread_mutex_unlock(&lock);
	if (!r && adv == 9) memset((void *)addr, 0, e - addr);
	return r;
}

const struct lx_vma *lx_vm_find(uint64_t addr) {
	for (int i = 0; i < lx_nvma; i++) if (addr >= lx_vmas[i].start && addr < lx_vmas[i].end) return &lx_vmas[i];
	return NULL;
}

int lx_vm_prot(uint64_t addr) {
	pthread_mutex_lock(&lock);
	const struct lx_vma *v = lx_vm_find(addr);
	int r = v && v->kind != LX_VMA_DEAD ? v->prot : -1;
	pthread_mutex_unlock(&lock);
	return r;
}

// A tracer's write into private memory that is read-only to the guest (Linux gives it a copy of the page), within one
// page. -> 0, or -EIO: shared memory, or code (never writable on iOS)
int lx_vm_poke(uint64_t addr, const void *b, size_t n) {
	pthread_mutex_lock(&lock);
	const struct lx_vma *v = lx_vm_find(addr);
	void *pg = (void *)TRUNC(addr);
	int ok = v && v->kind == LX_VMA_ANON && !mprotect(pg, PG, PROT_READ | PROT_WRITE);
	if (ok) {
		memcpy((void *)addr, b, n);
		mprotect(pg, PG, v->prot);
	}
	pthread_mutex_unlock(&lock);
	return ok ? 0 : -5;
}

uint64_t lx_vm_data(void) {  // bytes of private writable memory (RLIMIT_DATA)
	pthread_mutex_lock(&lock);
	uint64_t n = 0;
	for (int i = 0; i < lx_nvma; i++) if (lx_vmas[i].kind == LX_VMA_ANON && lx_vmas[i].prot & 2) n += lx_vmas[i].end - lx_vmas[i].start;
	pthread_mutex_unlock(&lock);
	return n;
}

uint64_t lx_vm_size(void) {  // bytes mapped for the guest (/proc VmSize)
	pthread_mutex_lock(&lock);
	uint64_t n = 0;
	for (int i = 0; i < lx_nvma; i++) if (lx_vmas[i].kind != LX_VMA_DEAD) n += lx_vmas[i].end - lx_vmas[i].start;
	pthread_mutex_unlock(&lock);
	return n;
}
