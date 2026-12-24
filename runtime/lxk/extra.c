// Syscalls beyond the core set: memfd, close_range, copy_file_range/sendfile, statx, statfs, fallocate, flock,
// pselect6, preadv/pwritev, rusage/times, scheduler/priority/capability/id stubs.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define A(i) (a[i])
#define H(i) lx_fd_host((int)a[i])

// Copies up to n bytes in->out; offsets are pointers to guest off_t (NULL = use and advance the fd position).
static long copy_range(int gin, uint64_t *poff_in, int gout, uint64_t *poff_out, size_t n) {
	int in = lx_fd_host(gin), out = lx_fd_host(gout);
	if (in < 0 || out < 0) return -9;
	static __thread char buf[65536];
	long total = 0;
	if (lx_write_limited(gout)) {
		long e = lx_write_check(gout, poff_out ? (int64_t)*poff_out : -1, &n);
		if (e) return e;
	}
	while (n) {
		size_t c = n < sizeof buf ? n : sizeof buf;
		ssize_t got = poff_in ? pread(in, buf, c, (off_t)*poff_in) : read(in, buf, c);
		if (got < 0) return total ? total : lx_err(errno);
		if (!got) break;
		for (ssize_t done = 0; done < got;) {
			ssize_t w = poff_out ? pwrite(out, buf + done, got - done, (off_t)*poff_out) : write(out, buf + done, got - done);
			if (w < 0) return total ? total : lx_err(errno);
			done += w; total += w;
			if (poff_out) *poff_out += w;
			if (poff_in) *poff_in += w;
		}
		n -= got;
		if (got < (ssize_t)c) break;
	}
	return total;
}

static void put_ts(uint8_t *p, int64_t s, uint32_t ns) { memcpy(p, &s, 8); memcpy(p + 8, &ns, 4); memset(p + 12, 0, 4); }

// preadv2, pwritev2(fd, iov, cnt, pos, pos_hi, flags): pos -1 is the current position
static long rw2(long nr, struct lx_regs *r) {
	uint64_t *a = r->x;
	int w = nr == 287, fd = H(0), h;
	uint64_t fl = A(5);
	if (fd < 0) return -9;
	if (fl & ~0x1full) return -95;  // HIPRI 1, DSYNC 2, SYNC 4, NOWAIT 8, APPEND 16
	struct stat st;
	if (fstat(fd, &st)) return lx_err(errno);
	if (fl & 8 && !S_ISREG(st.st_mode)) {
		struct pollfd p = {.fd = fd, .events = w ? POLLOUT : POLLIN};
		if (poll(&p, 1, 0) == 0) return -11;
	}
	// O_APPEND for this one write. shortcut: other holders of the open file see it meanwhile
	int append = w && fl & 16, hfl = 0;
	off_t was = 0;
	if (append) {
		if ((hfl = fcntl(fd, F_GETFL)) < 0 || fcntl(fd, F_SETFL, hfl | O_APPEND)) return lx_err(errno);
		if ((int64_t)A(3) != -1) was = lseek(fd, 0, SEEK_CUR);
	}
	long v;
	if (append || (int64_t)A(3) == -1) {
		struct lx_regs q = {.x = {A(0), A(1), A(2)}};
		v = sys_fs(w ? 66 : 65, &q, &h);
	} else if (w && lx_write_limited((int)A(0))) {
		v = lx_writev_checked((int)A(0), (const struct iovec *)A(1), (int)A(2), (int64_t)A(3));
	} else {
		ssize_t k = w ? pwritev(fd, (const struct iovec *)A(1), (int)A(2), (off_t)A(3))
		              : preadv(fd, (const struct iovec *)A(1), (int)A(2), (off_t)A(3));
		v = k < 0 ? lx_err(errno) : k;
	}
	if (append) {
		fcntl(fd, F_SETFL, hfl);
		if ((int64_t)A(3) != -1) lseek(fd, was, SEEK_SET);  // a given offset: the position stays
	}
	if (w && v > 0 && fl & 6) fsync(fd);
	return v;
}

// ---- scheduler: policies, priorities and affinity are kept per thread and told back; the host schedules ----
static struct lx_thread *sched_target(int pid) {  // 0 or a thread of this process; NULL: another's, or none
	struct lx_thread *self = lx_self();
	return !pid || pid == self->tid || pid == lx_getpid() ? self : lx_find_thread(pid);
}

static int prio_ok(int policy, int prio) { return policy == 1 || policy == 2 ? prio >= 1 && prio <= 99 : !prio; }

static long set_policy(struct lx_thread *t, int policy, int prio) {
	int p = policy & ~0x40000000;  // SCHED_RESET_ON_FORK
	if (p < 0 || p > 5 || p == 4 || !prio_ok(p, prio)) return -22;
	if ((p == 1 || p == 2) && !lx_capable(CAP_SYS_NICE)) return -1;  // RLIMIT_RTPRIO is 0
	if (t) t->sched.policy = policy, t->sched.rtprio = prio;
	return 0;
}

static long sys_sched(long nr, struct lx_regs *r) {
	uint64_t *a = r->x;
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	uint64_t online = ncpu >= 64 ? ~0ull : (1ull << ncpu) - 1;
	if (nr == 125 || nr == 126) {  // priority max, min
		int p = (int)A(0);
		if (p < 0 || p > 6 || p == 4) return -22;
		return p == 1 || p == 2 ? nr == 125 ? 99 : 1 : 0;
	}
	int pid = (int)A(0);
	if (pid < 0) return -22;
	struct lx_thread *t = sched_target(pid);
	if (!t && lk_getpgid(pid) < 0) return -3;  // another process: set has no effect, get shows the defaults
	struct lx_sched s = t ? t->sched : (struct lx_sched){0};
	if (!t && nr != 120 && nr != 121 && nr != 123 && nr != 127 && nr != 275 && !lx_capable(CAP_SYS_NICE) &&
	    lk_getcred(pid) >> 32 != lx_cred.u[1]) return -1;  // to set it: one's own
	switch (nr) {
	case 122: {  // setaffinity(pid, len, mask)
		uint64_t m = 0;
		memcpy(&m, (const void *)A(2), A(1) < 8 ? A(1) : 8);
		if (!(m & online)) return -22;
		if (t) t->sched.affinity = m & online;
		return 0;
	}
	case 123:  // getaffinity: one CPU per core
		if (A(1) < 8 || A(1) & 7) return -22;
		memset((void *)A(2), 0, A(1));
		*(uint64_t *)A(2) = s.affinity ? s.affinity : online;
		return 8;
	case 119: return !A(2) ? -22 : set_policy(t, (int)A(1), *(const int *)A(2));
	case 120: return s.policy;
	case 118: {  // setparam
		if (!A(1)) return -22;
		int prio = *(const int *)A(1);
		if (!prio_ok(s.policy & ~0x40000000, prio)) return -22;
		if (t) t->sched.rtprio = prio;
		return 0;
	}
	case 121: if (!A(1)) return -22; *(int *)A(1) = s.rtprio; return 0;
	case 127: {  // rr_get_interval
		if (!A(1)) return -14;
		struct timespec *ts = (struct timespec *)A(1);
		*ts = (struct timespec){0, (s.policy & 7) == 1 ? 0 : 100000000};
		return 0;
	}
	case 274: {  // setattr(pid, attr, flags): {u32 size, policy; u64 flags; s32 nice; u32 priority; ...}
		uint32_t *at = (uint32_t *)A(1);
		if (!at || A(2)) return -22;
		int big = (at[0] && at[0] < 48) || at[0] > 4096;
		for (uint32_t i = 14; !big && i < at[0] / 4; i++) big = at[i] != 0;  // fields we do not know
		if (big) { at[0] = 56; return -7; }  // E2BIG
		long e = set_policy(t, (int)at[1], (int)at[5]);
		if (!e && t && (at[1] == 0 || at[1] == 3)) e = lk_nice(0, lx_getpid(), 1, (int)at[4] < -20 ? -20 : (int)at[4] > 19 ? 19 : (int)at[4]);
		return e;
	}
	case 275: {  // getattr(pid, attr, size, flags)
		if (!A(1) || A(2) < 48 || A(3)) return -22;
		uint32_t at[14] = {A(2) < 56 ? (uint32_t)A(2) : 56, (uint32_t)(s.policy & ~0x40000000)};
		at[4] = (uint32_t)lx_nice_get();
		at[5] = (uint32_t)s.rtprio;
		memcpy((void *)A(1), at, at[0]);
		return 0;
	}
	}
	return -38;
}

// process_vm_readv / writev of the process itself (crash handlers read their own memory this way): EFAULT, not a
// fault, for what is not mapped. Other processes: EPERM, as without ptrace rights.
static long vm_rw(int write_, struct lx_regs *r) {
	uint64_t *a = r->x;
	int pid = (int)A(0);
	const struct iovec *l = (const struct iovec *)A(1), *m = (const struct iovec *)A(3);
	if (A(5) || A(2) > 1024 || A(4) > 1024) return -22;
	for (uint64_t i = 0; i < A(2) + A(4); i++) if ((int64_t)(i < A(2) ? l[i] : m[i - A(2)]).iov_len < 0) return -22;
	if (!sched_target(pid) || !pid) {  // another process: a tracee's, else EPERM
		long k = pid > 0 ? lx_pt_vm(write_, pid, l, A(2), m, A(4)) : -3;
		return k != -3 ? k : pid > 0 && lk_getpgid(pid) >= 0 ? -1 : -3;
	}
	size_t total = 0, lo = 0, mo = 0;
	for (uint64_t i = 0, j = 0; i < A(2) && j < A(4);) {
		if (lo == l[i].iov_len) { i++; lo = 0; continue; }
		if (mo == m[j].iov_len) { j++; mo = 0; continue; }
		uint64_t x = (uint64_t)l[i].iov_base + lo, y = (uint64_t)m[j].iov_base + mo;
		size_t n = l[i].iov_len - lo < m[j].iov_len - mo ? l[i].iov_len - lo : m[j].iov_len - mo;
		if (n > 0x4000 - (x & 0x3fff)) n = 0x4000 - (x & 0x3fff);
		if (n > 0x4000 - (y & 0x3fff)) n = 0x4000 - (y & 0x3fff);
		int px = lx_vm_prot(x), py = lx_vm_prot(y), nx = write_ ? 1 : 2, ny = write_ ? 2 : 1;
		if (px < 0 || py < 0 || !(px & nx) || !(py & ny)) return total ? (long)total : -14;
		if (write_) memcpy((void *)y, (const void *)x, n);
		else memcpy((void *)x, (const void *)y, n);
		total += n; lo += n; mo += n;
	}
	return (long)total;
}

long sys_extra(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	uint64_t *a = r->x;
	switch (nr) {
	case 285: {  // copy_file_range(in, *off_in, out, *off_out, len, flags): between regular files only
		struct stat s, d;
		int in = H(0), out = H(2), fi, fo;
		if (in < 0 || out < 0) return -9;
		if (A(5)) return -22;
		if (fstat(in, &s) || fstat(out, &d) || (fi = fcntl(in, F_GETFL)) < 0 || (fo = fcntl(out, F_GETFL)) < 0) return lx_err(errno);
		if (S_ISDIR(s.st_mode) || S_ISDIR(d.st_mode)) return -21;
		if (!S_ISREG(s.st_mode) || !S_ISREG(d.st_mode)) return -22;
		if ((fi & O_ACCMODE) == O_WRONLY || (fo & O_ACCMODE) == O_RDONLY || (fi | fo) & O_EVTONLY || fo & O_APPEND) return -9;
		int64_t pi = A(1) ? *(int64_t *)A(1) : lseek(in, 0, SEEK_CUR), po = A(3) ? *(int64_t *)A(3) : lseek(out, 0, SEEK_CUR), end;
		if (pi < 0 || po < 0) return -22;
		if (A(4) > INT64_MAX || __builtin_add_overflow(pi, (int64_t)A(4), &end) || __builtin_add_overflow(po, (int64_t)A(4), &end)) return -75;
		if (s.st_dev == d.st_dev && s.st_ino == d.st_ino && pi < po + (int64_t)A(4) && po < pi + (int64_t)A(4)) return -22;  // overlap
		if (po >= 1ll << 44) return -27;  // ext4's largest file
		return copy_range((int)A(0), (uint64_t *)A(1), (int)A(2), (uint64_t *)A(3), A(4));
	}
	case 47: {  // fallocate(fd, mode, off, len): 0 grows the file, KEEP_SIZE (1) only reserves, PUNCH_HOLE (2) zeroes
		int64_t off = (int64_t)A(2), len = (int64_t)A(3), end;
		struct stat st;
		if (H(0) < 0) return -9;
		if (off < 0 || len <= 0) return -22;
		if (A(1) != 0 && A(1) != 1 && A(1) != 3) return -95;
		if (__builtin_add_overflow(off, len, &end) || end > 1ll << 44) return -27;  // ext4's largest file
		if ((fcntl(H(0), F_GETFL) & O_ACCMODE) == O_RDONLY) return -9;
		if (fstat(H(0), &st)) return lx_err(errno);
		if (!S_ISREG(st.st_mode)) return S_ISFIFO(st.st_mode) ? -29 : -19;
		if (A(1) & 2 && lx_seals(H(0)) > 0 && lx_seals(H(0)) & (8 | 0x10)) return -1;  // punching a sealed memfd
		if (!(A(1) & 1) && end > st.st_size) {  // not KEEP_SIZE
			long e = lx_size_check(H(0), end);
			if (e) return e;
		}
		if (A(1) == 3) {
			static const char zero[65536];  // shortcut: writes zeros, which frees no disk space
			if (end > st.st_size) end = st.st_size;
			while (off < end) {
				ssize_t w = pwrite(H(0), zero, end - off < (int64_t)sizeof zero ? (size_t)(end - off) : sizeof zero, off);
				if (w <= 0) return w ? lx_err(errno) : -5;
				off += w;
			}
			return 0;
		}
		if (end > st.st_size) {  // ENOSPC now, not at a later write (or SIGBUS through a mapping)
			fstore_t f = {F_ALLOCATEALL, F_PEOFPOSMODE, 0, end - st.st_size, 0};
			if (fcntl(H(0), F_PREALLOCATE, &f) && errno == ENOSPC) return -28;
			if (!A(1) && ftruncate(H(0), end)) return lx_err(errno);
		}
		return 0;
	}
	case 291: {  // statx(dirfd, path, flags, mask, buf): built on newfstatat
		if (A(2) & ~0x7900ull || (A(2) & 0x6000) == 0x6000 || A(3) & 0x80000000u) return -22;
		struct lx_regs f = {0};
		uint8_t st[128], *o = (uint8_t *)A(4);
		f.x[0] = A(0); f.x[1] = A(1); f.x[2] = (uint64_t)st; f.x[3] = A(2) & (0x100 | 0x1000);  // NOFOLLOW, EMPTY_PATH
		int h;
		long rc = sys_fs(79, &f, &h);
		if (rc) return rc;
		uint64_t dev, ino, rdev, size, blocks; uint32_t mode, nlink, uid, gid, blksize;
		int64_t at[2], mt[2], ct[2];
		memcpy(&dev, st, 8); memcpy(&ino, st + 8, 8); memcpy(&mode, st + 16, 4); memcpy(&nlink, st + 20, 4);
		memcpy(&uid, st + 24, 4); memcpy(&gid, st + 28, 4); memcpy(&rdev, st + 32, 8); memcpy(&size, st + 48, 8);
		memcpy(&blksize, st + 56, 4); memcpy(&blocks, st + 64, 8);
		memcpy(at, st + 72, 16); memcpy(mt, st + 88, 16); memcpy(ct, st + 104, 16);
		memset(o, 0, 256);
		uint32_t mask = 0x7ff;  // STATX_BASIC_STATS
		uint16_t m16 = (uint16_t)mode;
		memcpy(o, &mask, 4); memcpy(o + 4, &blksize, 4); memcpy(o + 16, &nlink, 4); memcpy(o + 20, &uid, 4);
		memcpy(o + 24, &gid, 4); memcpy(o + 28, &m16, 2);
		memcpy(o + 32, &ino, 8); memcpy(o + 40, &size, 8); memcpy(o + 48, &blocks, 8);
		put_ts(o + 64, at[0], (uint32_t)at[1]); put_ts(o + 96, ct[0], (uint32_t)ct[1]);  // btime (o+80) not in mask
		put_ts(o + 112, mt[0], (uint32_t)mt[1]);
		uint32_t dv[4] = {(uint32_t)(rdev >> 8) & 0xfff, (uint32_t)(rdev & 0xff), (uint32_t)(dev >> 8) & 0xfff, (uint32_t)(dev & 0xff)};
		memcpy(o + 128, dv, 16);
		return 0;
	}
	case 45: {  // truncate
		char hp[1200];
		long rc = lx_path(-100, (const char *)A(0), hp, sizeof hp);
		struct stat st;
		if (rc || (rc = lx_may_path(hp, 2)) || (!stat(hp, &st) && (rc = lx_may_change(-1, hp)))) return rc;
		if ((int64_t)A(1) >= 0 && lx_rlim_cur(1) != ~0ull && !stat(hp, &st) && S_ISREG(st.st_mode) &&
		    A(1) > lx_rlim_cur(1) && (off_t)A(1) > st.st_size) {
			lx_signal_thread(lx_self(), 25);
			return -27;
		}
		if (!lx_privileged()) lx_drop_setid(-1, hp);
		return truncate(hp, (off_t)A(1)) ? lx_err(errno) : 0;
	}
	case 84: {  // sync_file_range(fd, off, n, flags): the system writes back when it likes
		struct stat st;
		if (H(0) < 0) return -9;
		if (A(3) & ~7ull || (int64_t)A(1) < 0 || (int64_t)A(2) < 0 || (int64_t)(A(1) + A(2)) < 0) return -22;
		return !fstat(H(0), &st) && (S_ISREG(st.st_mode) || S_ISBLK(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) ? 0 : -29;
	}
	case 267: if (H(0) < 0) return -9; sync(); return 0;  // syncfs
	case 69: case 70: {  // preadv, pwritev (offset in x3)
		if (nr == 70 && lx_write_limited((int)A(0)) && (int64_t)A(3) >= 0)
			return lx_writev_checked((int)A(0), (const struct iovec *)A(1), (int)A(2), (int64_t)A(3));
		ssize_t v = nr == 69 ? preadv(H(0), (const struct iovec *)A(1), (int)A(2), (off_t)A(3))
		                     : pwritev(H(0), (const struct iovec *)A(1), (int)A(2), (off_t)A(3));
		return v < 0 ? lx_err(errno) : v;
	}
	case 286: case 287: return rw2(nr, r);
	case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16:
		return lx_sys_xattr(nr, r);
	// privileged or unsupported-by-design calls: EPERM (settimeofday, clock_settime, reboot,
	// swapon/off, acct, module/kexec loading)
	case 170: case 112: case 142: case 224: case 225:
	case 58: return lx_capable(26 /* CAP_SYS_TTY_CONFIG */) ? 0 : -1;  // vhangup. shortcut: nothing is hung up
	case 89: case 104: case 105: case 106: case 273: case 294: return -1;
	// no namespaces: EPERM is what an unprivileged Linux process gets, and sandboxers (bubblewrap via glycin)
	// recognise it and fall back to running unsandboxed
	case 97: {  // unshare: FS, FILES, SYSVSEM of a process are already its own (shortcut: not of one thread of many)
		if (A(0) & (0x7e020000ull | 0x80)) return -1;
		if (A(0) & ~0x50f00ull) return -22;
		return A(0) & 0x10900 && lx_thread_count() > 1 ? -22 : 0;  // VM, SIGHAND, THREAD: single-threaded only
	}
	case 268: {  // setns(fd, type): a /proc/PID/ns file (an empty nameless one) is one we may not enter
		struct stat st;
		if (H(0) < 0 || fstat(H(0), &st)) return -9;
		return S_ISREG(st.st_mode) && !st.st_nlink && !st.st_size ? -1 : -22;
	}
	case 171: case 266: {  // adjtimex(tx), clock_adjtime(clock, tx): reading only
		if (nr == 266 && A(0) != 0) return -95;
		uint8_t *tx = (uint8_t *)A(nr == 266 ? 1 : 0);
		uint32_t modes;
		if (!tx) return -14;
		memcpy(&modes, tx, 4);
		if (modes && modes != 0xa001 /* ADJ_OFFSET_SS_READ */) return -1;
		struct timeval tv;
		gettimeofday(&tv, NULL);
		int64_t precision = 1, tolerance = 500 << 16, now[2] = {tv.tv_sec, tv.tv_usec}, tick = 10000;
		memset(tx + 4, 0, 208 - 4);  // struct timex: offset, frequency, errors 0 (the host keeps the clock)
		memcpy(tx + 56, &precision, 8); memcpy(tx + 64, &tolerance, 8); memcpy(tx + 72, now, 16); memcpy(tx + 88, &tick, 8);
		return 0;  // TIME_OK
	}
	case 92: {  // personality: kept and told, nothing changes (guests have no address randomisation to turn off)
		struct lx_thread *t = lx_self();
		uint32_t old = t->sched.persona, v = (uint32_t)A(0);
		if (v != 0xffffffffu) t->sched.persona = v;
		return old;
	}
	case 168: {  // getcpu(cpu, node, cache)
		size_t c = 0;
		pthread_cpu_number_np(&c);
		if (A(0)) *(uint32_t *)A(0) = (uint32_t)c;
		if (A(1)) *(uint32_t *)A(1) = 0;
		return 0;
	}
	case 30: case 31: {  // ioprio_set(which, who, prio), ioprio_get: kept, the host schedules as it likes
		if (A(0) < 1 || A(0) > 3) return -22;
		if (nr == 30 && (A(2) >> 13) > 3) return -22;
		struct lx_thread *t = sched_target(A(1) && A(0) == 1 ? (int)A(1) : 0);
		if (A(1) && A(0) == 1 && !t) return lk_getpgid((int)A(1)) < 0 ? -3 : nr == 30 ? 0 : 4;
		if (nr == 31) return t->sched.ioprio;
		t->sched.ioprio = (int)A(2);
		return 0;
	}
	case 118: case 119: case 120: case 121: case 122: case 123: case 125: case 126: case 127: case 274: case 275:
		return sys_sched(nr, r);
	case 213: {  // readahead
		struct stat st;
		if (H(0) < 0 || fstat(H(0), &st) || (fcntl(H(0), F_GETFL) & O_ACCMODE) == O_WRONLY) return -9;
		return S_ISREG(st.st_mode) ? 0 : -22;
	}
	case 100: {  // get_robust_list(pid, head*, len*)
		struct lx_thread *t = sched_target((int)A(0));
		if (!t) return lk_getpgid((int)A(0)) < 0 ? -3 : -1;
		*(uint64_t *)A(1) = t->robust;
		*(uint64_t *)A(2) = 24;
		return 0;
	}
	case 117: return sys_ptrace(r);
	case 270: case 271: return vm_rw(nr == 271, r);  // process_vm_readv, writev
	}
	*handled = 0;
	return 0;
}
