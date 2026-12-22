// Syscalls beyond the core set: memfd, close_range, copy_file_range/sendfile, statx, statfs, fallocate, flock,
// pselect6, preadv/pwritev, rusage/times, scheduler/priority/capability/id stubs, xattr (unsupported), mlock/msync.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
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

long sys_extra(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	uint64_t *a = r->x;
	switch (nr) {
	case 436: {  // close_range(first, last, flags): CLOSE_RANGE_UNSHARE 2 (no-op: fds are per process), CLOEXEC 4
		uint64_t lo = A(0), hi = A(1) >= LX_MAXFD ? LX_MAXFD - 1 : A(1);
		if ((A(2) & ~6ull) || A(0) > A(1)) return -22;
		for (uint64_t g = lo; g <= hi; g++) {
			if (lx_fd_host((int)g) < 0) continue;
			if (A(2) & 4) lx_files[g].cloexec = 1; else lx_fd_close((int)g);
		}
		return 0;
	}
	case 279: {  // memfd_create: an unlinked host temp file (MAP_SHARED works; fork shares it via the fd)
		if (A(1) & ~7ull) return -22;
		const char *d = getenv("TMPDIR");
		char p[1100];
		snprintf(p, sizeof p, "%s/lxk-memfd-XXXXXX", d && *d ? d : "/tmp");
		int h = mkstemp(p);
		if (h < 0) return lx_err(errno);
		unlink(p);
		return lx_fd_install(h, 0, -1, A(1) & 1, 0);  // MFD_CLOEXEC; sealing (F_ADD_SEALS) is not implemented
	}
	case 285:  // copy_file_range(in, *off_in, out, *off_out, len, flags)
		if (A(5)) return -22;
		return copy_range((int)A(0), (uint64_t *)A(1), (int)A(2), (uint64_t *)A(3), A(4));
	case 71:   // sendfile(out, in, *off, count)
		return copy_range((int)A(1), (uint64_t *)A(2), (int)A(0), NULL, A(3));
	case 291: {  // statx(dirfd, path, flags, mask, buf): built on newfstatat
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
	case 43: case 44: {  // statfs(path, buf), fstatfs(fd, buf)
		struct statfs s;
		char hp[1200];
		if (nr == 43) {
			long rc = lx_path(-100, (const char *)A(0), hp, sizeof hp);
			if (rc) return rc;
			if (statfs(hp, &s)) return lx_err(errno);
		} else if (fstatfs(H(0), &s)) return lx_err(errno);
		uint64_t o[15] = {0x01021994 /* TMPFS_MAGIC: generic */, s.f_bsize, s.f_blocks, s.f_bfree, s.f_bavail, s.f_files, s.f_ffree};
		o[8] = 255; o[9] = s.f_bsize;
		memcpy((void *)A(1), o, sizeof o);
		return 0;
	}
	case 45: {  // truncate
		char hp[1200];
		long rc = lx_path(-100, (const char *)A(0), hp, sizeof hp);
		if (rc) return rc;
		return truncate(hp, (off_t)A(1)) ? lx_err(errno) : 0;
	}
	case 47: {  // fallocate(fd, mode, off, len): grow the file; KEEP_SIZE is a no-op; hole punching is unsupported
		if (A(1) & ~1ull) return -95;
		if (H(0) < 0) return -9;
		if (A(1) & 1) return 0;
		struct stat st;
		if (fstat(H(0), &st)) return lx_err(errno);
		if ((int64_t)A(3) <= 0 || (int64_t)A(2) < 0) return -22;
		return (uint64_t)st.st_size < A(2) + A(3) && ftruncate(H(0), (off_t)(A(2) + A(3))) ? lx_err(errno) : 0;
	}
	case 32: return flock(H(0), (int)A(1)) ? lx_err(errno) : 0;  // LOCK_SH/EX/NB/UN have the same values
	case 84: return H(0) < 0 ? -9 : 0;  // sync_file_range
	case 267: sync(); return 0;        // syncfs
	case 69: case 70: {  // preadv, pwritev (offset in x3)
		ssize_t v = nr == 69 ? preadv(H(0), (const struct iovec *)A(1), (int)A(2), (off_t)A(3))
		                     : pwritev(H(0), (const struct iovec *)A(1), (int)A(2), (off_t)A(3));
		return v < 0 ? lx_err(errno) : v;
	}
	case 286: case 287: {  // preadv2, pwritev2 (offset -1 = current position; flags ignored)
		int fd = H(0), w = nr == 287;
		if (fd < 0) return -9;
		const struct iovec *iv = (const struct iovec *)A(1);
		ssize_t v = (int64_t)A(3) == -1 ? (w ? writev(fd, iv, (int)A(2)) : readv(fd, iv, (int)A(2)))
		                                : (w ? pwritev(fd, iv, (int)A(2), (off_t)A(3)) : preadv(fd, iv, (int)A(2), (off_t)A(3)));
		return v < 0 ? lx_err(errno) : v;
	}
	case 72: {  // pselect6(n, r, w, x, timeout, sigmask): via poll
		int n = (int)A(0);
		if (n < 0 || n > LX_MAXFD) return -22;
		struct pollfd p[LX_MAXFD];
		uint64_t *set[3] = {(uint64_t *)A(1), (uint64_t *)A(2), (uint64_t *)A(3)};
		static const short ev[3] = {POLLIN, POLLOUT, POLLPRI};
		int np = 0, idx[LX_MAXFD];
		for (int fd = 0; fd < n; fd++) {
			short e = 0;
			for (int k = 0; k < 3; k++) if (set[k] && (set[k][fd / 64] >> (fd % 64) & 1)) e |= ev[k];
			if (!e) continue;
			int h = lx_fd_host(fd);
			if (h < 0) return -9;
			p[np] = (struct pollfd){.fd = h, .events = e};
			idx[np++] = fd;
		}
		const struct timespec *t = (const struct timespec *)A(4);
		int ms = t ? (int)(t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000) : -1;
		int v = poll(p, np, ms);
		if (v < 0) return lx_err(errno);
		short ready[3] = {POLLIN | POLLHUP | POLLERR, POLLOUT | POLLERR, POLLPRI};
		uint64_t in[3][LX_MAXFD / 64];
		for (int k = 0; k < 3; k++) { if (set[k]) memcpy(in[k], set[k], ((n + 63) / 64) * 8); }
		for (int k = 0; k < 3; k++) if (set[k]) memset(set[k], 0, ((n + 63) / 64) * 8);
		long cnt = 0;
		for (int i = 0; i < np; i++) for (int k = 0; k < 3; k++) {
			int fd = idx[i];
			if (set[k] && (in[k][fd / 64] >> (fd % 64) & 1) && (p[i].revents & ready[k])) { set[k][fd / 64] |= 1ull << (fd % 64); cnt++; }
		}
		return cnt;
	}
	case 165: {  // getrusage(who, struct rusage): the 14 longs after the two timevals match Darwin
		struct rusage u;
		int who = (int)A(0);
		if (who != 0 && who != -1) return -22;  // RUSAGE_THREAD is not distinguished
		if (getrusage(who ? RUSAGE_CHILDREN : RUSAGE_SELF, &u)) return lx_err(errno);
		int64_t *o = (int64_t *)A(1);
		memset(o, 0, 144);
		o[0] = u.ru_utime.tv_sec; o[1] = u.ru_utime.tv_usec; o[2] = u.ru_stime.tv_sec; o[3] = u.ru_stime.tv_usec;
		memcpy(&o[4], &u.ru_maxrss, 14 * 8);
		return 0;
	}
	case 153: { struct tms t; clock_t c = times(&t); if (A(0)) memcpy((void *)A(0), &t, 32); return (long)c; }  // 100 Hz on both
	case 163: case 164: {  // getrlimit/setrlimit: same answers as prlimit64
		if (nr == 164) return 0;
		uint64_t *o = (uint64_t *)A(1);
		o[0] = o[1] = ~0ull;
		if (A(0) == 3) o[0] = o[1] = 8 << 20;
		if (A(0) == 7) o[0] = o[1] = 1024;
		return 0;
	}
	case 168: if (A(0)) *(uint32_t *)A(0) = 0; if (A(1)) *(uint32_t *)A(1) = 0; return 0;  // getcpu
	case 140: return 20;  // getpriority: the raw syscall returns 20 - nice
	case 141: case 30: case 31: return 0;  // setpriority, ioprio_set/get (IOPRIO_CLASS_NONE)
	case 118: case 119: case 122: case 274: return 0;  // sched_setparam/setscheduler/setaffinity/setattr
	case 120: case 125: case 126: return 0;             // sched_getscheduler (SCHED_OTHER), priority max/min
	case 121: if (A(1)) *(int *)A(1) = 0; return 0;     // sched_getparam: priority 0
	case 127: if (A(1)) memset((void *)A(1), 0, 16); return 0;  // sched_rr_get_interval
	case 92: return 0;    // personality: PER_LINUX
	case 143: case 144: case 145: case 146: case 147: case 149: case 151: case 152: case 159: return 0;  // set*id: always root
	case 148: case 150:   // getresuid/getresgid
		memset((void *)A(0), 0, 4); memset((void *)A(1), 0, 4); memset((void *)A(2), 0, 4);
		return 0;
	case 90: {  // capget: root has every capability
		uint32_t *h = (uint32_t *)A(0);
		if (h[0] != 0x19980330 && h[0] != 0x20071026 && h[0] != 0x20080522) { h[0] = 0x20080522; return -22; }
		if (A(1)) memset((void *)A(1), 0xff, h[0] == 0x19980330 ? 12 : 24);
		return 0;
	}
	case 91: return 0;  // capset
	case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16:
		return -95;  // xattr calls: ENOTSUP, as on a filesystem without xattrs
	case 227: {  // msync: Linux MS_ASYNC 1, MS_INVALIDATE 2, MS_SYNC 4
		int f = (A(2) & 4 ? MS_SYNC : MS_ASYNC) | (A(2) & 2 ? MS_INVALIDATE : 0);
		return msync((void *)A(0), A(1), f) ? lx_err(errno) : 0;
	}
	case 228: case 229: case 230: case 231: case 284: return 0;  // mlock, munlock, mlockall, munlockall, mlock2
	case 232: memset((void *)A(2), 1, (A(1) + 16383) / 16384); return 0;  // mincore: everything resident
	case 170: case 171: case 117: return -1;  // settimeofday, adjtimex, ptrace: EPERM
	}
	*handled = 0;
	return 0;
}
