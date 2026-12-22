// Syscalls beyond the core set: memfd, close_range, copy_file_range/sendfile, statx, statfs, fallocate, flock,
// pselect6, preadv/pwritev, rusage/times, scheduler/priority/capability/id stubs.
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

long sys_extra(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	uint64_t *a = r->x;
	switch (nr) {
	case 285:  // copy_file_range(in, *off_in, out, *off_out, len, flags)
		if (A(5)) return -22;
		return copy_range((int)A(0), (uint64_t *)A(1), (int)A(2), (uint64_t *)A(3), A(4));
	case 47: {  // fallocate(fd, mode, off, len): 0 grows the file, KEEP_SIZE (1) only reserves, PUNCH_HOLE (2) zeroes
		int64_t off = (int64_t)A(2), len = (int64_t)A(3), end;
		struct stat st;
		if (H(0) < 0) return -9;
		if (off < 0 || len <= 0) return -22;
		if (A(1) != 0 && A(1) != 1 && A(1) != 3) return -95;
		if (__builtin_add_overflow(off, len, &end)) return -27;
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
		if (rc) return rc;
		struct stat st;
		if ((int64_t)A(1) >= 0 && lx_rlim_cur(1) != ~0ull && !stat(hp, &st) && S_ISREG(st.st_mode) &&
		    A(1) > lx_rlim_cur(1) && (off_t)A(1) > st.st_size) {
			lx_signal_thread(lx_self(), 25);
			return -27;
		}
		return truncate(hp, (off_t)A(1)) ? lx_err(errno) : 0;
	}
	case 84: return H(0) < 0 ? -9 : 0;  // sync_file_range
	case 267: sync(); return 0;        // syncfs
	case 69: case 70: {  // preadv, pwritev (offset in x3)
		if (nr == 70 && lx_write_limited((int)A(0)) && (int64_t)A(3) >= 0)
			return lx_writev_checked((int)A(0), (const struct iovec *)A(1), (int)A(2), (int64_t)A(3));
		ssize_t v = nr == 69 ? preadv(H(0), (const struct iovec *)A(1), (int)A(2), (off_t)A(3))
		                     : pwritev(H(0), (const struct iovec *)A(1), (int)A(2), (off_t)A(3));
		return v < 0 ? lx_err(errno) : v;
	}
	case 286: case 287: {  // preadv2, pwritev2 (offset -1 = current position; flags ignored)
		int fd = H(0), w = nr == 287;
		if (fd < 0) return -9;
		const struct iovec *iv = (const struct iovec *)A(1);
		if (w && lx_write_limited((int)A(0)))
			return lx_writev_checked((int)A(0), iv, (int)A(2), (int64_t)A(3) < 0 ? -1 : (int64_t)A(3));
		ssize_t v = (int64_t)A(3) == -1 ? (w ? writev(fd, iv, (int)A(2)) : readv(fd, iv, (int)A(2)))
		                                : (w ? pwritev(fd, iv, (int)A(2), (off_t)A(3)) : preadv(fd, iv, (int)A(2), (off_t)A(3)));
		return v < 0 ? lx_err(errno) : v;
	}
	case 168: if (A(0)) *(uint32_t *)A(0) = 0; if (A(1)) *(uint32_t *)A(1) = 0; return 0;  // getcpu
	case 30: case 31: return 0;  // ioprio_set/get (IOPRIO_CLASS_NONE)
	case 118: case 119: case 122: case 274: return 0;  // sched_setparam/setscheduler/setaffinity/setattr
	case 120: case 125: case 126: return 0;             // sched_getscheduler (SCHED_OTHER), priority max/min
	case 121: if (A(1)) *(int *)A(1) = 0; return 0;     // sched_getparam: priority 0
	case 127: if (A(1)) memset((void *)A(1), 0, 16); return 0;  // sched_rr_get_interval
	case 92: return 0;    // personality: PER_LINUX
	case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16:
		return lx_sys_xattr(nr, r);
	// privileged or unsupported-by-design calls: EPERM (settimeofday, adjtimex, ptrace, clock_settime, clock_adjtime,
	// syslog, reboot, swapon/off, vhangup, acct, module/kexec loading)
	case 170: case 171: case 117: case 112: case 266: case 116: case 142: case 224: case 225:
	case 58: case 89: case 104: case 105: case 106: case 273: case 294: return -1;
	}
	*handled = 0;
	return 0;
}
