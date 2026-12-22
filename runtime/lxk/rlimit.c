// Resource limits (getrlimit, setrlimit, prlimit64, /proc/PID/limits), per guest process: inherited over fork, vfork
// and exec, and kept in the kernel server too, for other processes. Never the host's: they would hit lxk's own files.
// Enforced where programs can tell: RLIMIT_NOFILE (fd.c, poll), RLIMIT_FSIZE (here), RLIMIT_SIGPENDING (signal.c),
// RLIMIT_CPU (misc.c), RLIMIT_AS and DATA (mem.c).
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>

#define INF ~0ull
static struct lx_rlim table[LX_RLIM_N];

struct lx_rlim *lx_rlimits(void) {  // the calling thread's: a vfork child has its own
	struct lx_vview *v = lx_vview();
	return v ? v->rl : table;
}
uint64_t lx_rlim_cur(int res) { return lx_rlimits()[res].cur; }

void lx_rlimit_defaults(struct lx_rlim *l) {
	for (int i = 0; i < LX_RLIM_N; i++) l[i] = (struct lx_rlim){INF, INF};
	l[3].cur = 8 << 20;                              // STACK
	l[4].cur = 0;                                    // CORE
	l[6] = l[11] = (struct lx_rlim){32768, 32768};   // NPROC, SIGPENDING
	l[7] = (struct lx_rlim){LX_MAXFD, LX_MAXFD};     // NOFILE: the fd table (fs.nr_open)
	l[8] = (struct lx_rlim){8 << 20, 8 << 20};       // MEMLOCK
	l[12] = (struct lx_rlim){819200, 819200};        // MSGQUEUE
	l[13] = l[14] = (struct lx_rlim){0, 0};          // NICE, RTPRIO
}

void lx_rlimit_remote(int res, const struct lx_rlim *v) {
	table[res] = *v;
	if (!res) lx_cpu_limit();
}  // prlimit from another process

static long prlimit_(int pid, int res, const struct lx_rlim *nw, struct lx_rlim *old) {
	if ((unsigned)res >= LX_RLIM_N) return -22;
	struct lx_rlim v = {0, 0}, was;
	if (nw) {
		memcpy(&v, nw, sizeof v);
		if (v.cur > v.max) return -22;
		if (res == 7 && v.max > LX_MAXFD) return -1;
	}
	int self = !pid || pid == lx_getpid() || (pid > 0 && lx_find_thread(pid));
	if (self) {
		struct lx_rlim *l = &lx_rlimits()[res];
		was = *l;
		if (nw) {
			if (v.max > was.max && !lx_capable(CAP_SYS_RESOURCE)) return -1;
			*l = v;
			lk_rlimit(lx_getpid(), res, &v, NULL);
			if (!res) lx_cpu_limit();
		}
	} else {
		long e = lk_rlimit(pid, res, nw ? &v : NULL, &was);
		if (e) return e;
	}
	if (old) memcpy(old, &was, sizeof was);
	return 0;
}

long lx_sys_rlimit(long nr, struct lx_regs *r) {
	if (nr == 261) return prlimit_((int)r->x[0], (int)r->x[1], (const void *)r->x[2], (void *)r->x[3]);
	if (!r->x[1]) return -14;
	return prlimit_(0, (int)r->x[0], nr == 164 ? (const void *)r->x[1] : NULL, nr == 163 ? (void *)r->x[1] : NULL);
}

void lx_rlimit_proc(FILE *f, int pid) {
	static const char *const name[LX_RLIM_N][2] = {
		{"cpu time", "seconds"}, {"file size", "bytes"}, {"data size", "bytes"}, {"stack size", "bytes"},
		{"core file size", "bytes"}, {"resident set", "bytes"}, {"processes", "processes"}, {"open files", "files"},
		{"locked memory", "bytes"}, {"address space", "bytes"}, {"file locks", "locks"}, {"pending signals", "signals"},
		{"msgqueue size", "bytes"}, {"nice priority", ""}, {"realtime priority", ""}, {"realtime timeout", "us"}};
	struct lx_rlim l[LX_RLIM_N];
	if (pid == lx_getpid()) memcpy(l, lx_rlimits(), sizeof l);
	else if (lk_rlimits(pid, l)) return;
	fprintf(f, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");
	for (int i = 0; i < LX_RLIM_N; i++) {
		char n[32], v[2][24];
		snprintf(n, sizeof n, "Max %s", name[i][0]);
		for (int k = 0; k < 2; k++) {
			uint64_t x = k ? l[i].max : l[i].cur;
			if (x == INF) strcpy(v[k], "unlimited");
			else snprintf(v[k], sizeof v[k], "%llu", (unsigned long long)x);
		}
		fprintf(f, "%-25s %-20s %-20s %-10s\n", n, v[0], v[1], name[i][1]);
	}
}

// ---- RLIMIT_FSIZE ----
static long too_big(void) {
	lx_signal_thread(lx_self(), 25);  // SIGXFSZ
	return -27;                       // EFBIG
}

// ---- memfd seals: enforced where the file is written, resized or mapped (fcntl: fs.c) ----
int lx_seals(int h) {
	uint32_t s;
	return fgetxattr(h, LX_SEALS, &s, sizeof s, 0, 0) == sizeof s ? (int)s : -1;
}

// Is there anything to check before writing to guest fd g?
int lx_write_limited(int g) { return lx_rlim_cur(1) != INF || (g >= 0 && g < LX_MAXFD && lx_files[g].host >= 0 && lx_files[g].anon); }

// A write of *n bytes at pos (-1: the fd's position) to guest fd g: may cut *n. -> 0 / -errno
long lx_write_check(int g, int64_t pos, size_t *n) {
	uint64_t lim = lx_rlim_cur(1);
	int h = lx_fd_host(g);
	struct stat st;
	if (h < 0 || !*n || fstat(h, &st) || !S_ISREG(st.st_mode)) return 0;
	int fl = fcntl(h, F_GETFL);
	if (fl < 0 || (fl & O_ACCMODE) == O_RDONLY) return 0;  // the write reports EBADF
	if (pos < 0) pos = fl & O_APPEND ? st.st_size : lseek(h, 0, SEEK_CUR);
	int seals = lx_files[g].anon ? lx_seals(h) : -1;
	// F_SEAL_WRITE, FUTURE_WRITE; GROW: shortcut, a write that only starts inside the file fails whole
	if (seals > 0 && (seals & (8 | 0x10) || (seals & 4 && (uint64_t)pos + *n > (uint64_t)st.st_size))) return -1;
	if (lim != INF) {
		if ((uint64_t)pos >= lim) return too_big();
		if (*n > lim - (uint64_t)pos) *n = (size_t)(lim - (uint64_t)pos);
	}
	return 0;
}

// The file of host fd h is to get size `size` (truncate, fallocate): 0 / -errno
long lx_size_check(int h, int64_t size) {
	struct stat st;
	if (size < 0 || fstat(h, &st) || !S_ISREG(st.st_mode)) return 0;
	int seals = st.st_nlink ? -1 : lx_seals(h);
	if (seals > 0 && ((seals & 2 && size < st.st_size) || (seals & 4 && size > st.st_size))) return -1;  // SHRINK, GROW
	if ((uint64_t)size > lx_rlim_cur(1) && size > st.st_size) return too_big();
	return 0;
}

// writev / pwritev (pos -1: at the fd's position) of a limited fd
long lx_writev_checked(int g, const struct iovec *iv, int cnt, int64_t pos) {
	struct iovec cut[1024];
	int h = lx_fd_host(g);
	if (h < 0) return -9;
	if (cnt < 0 || cnt > 1024) return -22;
	size_t all = 0, n;
	for (int i = 0; i < cnt; i++) all += iv[i].iov_len;
	n = all;
	long e = lx_write_check(g, pos, &n);
	if (e) return e;
	if (n < all) {
		size_t left = n;
		int k = 0;
		for (; left && k < cnt; k++) {
			cut[k] = iv[k];
			if (cut[k].iov_len > left) cut[k].iov_len = left;
			left -= cut[k].iov_len;
		}
		iv = cut;
		cnt = k;
	}
	ssize_t w = pos < 0 ? writev(h, iv, cnt) : pwritev(h, iv, cnt, (off_t)pos);
	return w < 0 ? lx_err(errno) : w;
}
