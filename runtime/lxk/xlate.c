// Darwin <-> Linux (aarch64) constant and struct translation.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>

// Darwin errno -> Linux errno. 1..34 are identical but for 11 (EDEADLK; Linux: EAGAIN); the rest differ.
static const unsigned char ERR[] = {
	[EAGAIN] = 11, [EINPROGRESS] = 115, [EALREADY] = 114, [ENOTSOCK] = 88, [EDESTADDRREQ] = 89,
	[EMSGSIZE] = 90, [EPROTOTYPE] = 91, [ENOPROTOOPT] = 92, [EPROTONOSUPPORT] = 93, [ESOCKTNOSUPPORT] = 94,
	[ENOTSUP] = 95, [EPFNOSUPPORT] = 96, [EAFNOSUPPORT] = 97, [EADDRINUSE] = 98, [EADDRNOTAVAIL] = 99,
	[ENETDOWN] = 100, [ENETUNREACH] = 101, [ENETRESET] = 102, [ECONNABORTED] = 103, [ECONNRESET] = 104,
	[ENOBUFS] = 105, [EISCONN] = 106, [ENOTCONN] = 107, [ESHUTDOWN] = 108, [ETOOMANYREFS] = 109,
	[ETIMEDOUT] = 110, [ECONNREFUSED] = 111, [ELOOP] = 40, [ENAMETOOLONG] = 36, [EHOSTDOWN] = 112,
	[EHOSTUNREACH] = 113, [ENOTEMPTY] = 39, [EUSERS] = 87, [EDQUOT] = 122, [ESTALE] = 116, [ENOLCK] = 37,
	[ENOSYS] = 38, [EOVERFLOW] = 75, [ECANCELED] = 125, [EIDRM] = 43, [ENOMSG] = 42, [EILSEQ] = 84,
	[EBADMSG] = 74, [EMULTIHOP] = 72, [ENODATA] = 61, [ENOLINK] = 67, [ENOSR] = 63, [ENOSTR] = 60,
	[EPROTO] = 71, [ETIME] = 62, [EOPNOTSUPP] = 95, [ENOTRECOVERABLE] = 131, [EOWNERDEAD] = 130, [EREMOTE] = 66,
	// what Linux has no name for
	[EPROCLIM] = 11, [EFTYPE] = 22, [ENOATTR] = 61, [EBADEXEC] = 8, [EBADARCH] = 8, [ESHLIBVERS] = 8, [EBADMACHO] = 8,
	[EAUTH] = 13, [ENEEDAUTH] = 13, [EQFULL] = 105,
};

long lx_err(int e) {
	if (e == EDEADLK) return -35;
	if (e > 0 && e <= 34) return -e;
	if (e > 0 && (size_t)e < sizeof ERR && ERR[e]) return -(long)ERR[e];
	return -5;  // EIO
}

// Linux aarch64 (arch/arm64 uses the ARM values for O_DIRECTORY/O_NOFOLLOW/O_DIRECT/O_LARGEFILE)
#define L_O_CREAT 0100
#define L_O_EXCL 0200
#define L_O_NOCTTY 0400
#define L_O_TRUNC 01000
#define L_O_APPEND 02000
#define L_O_NONBLOCK 04000
#define L_O_DSYNC 010000
#define L_O_DIRECTORY 040000
#define L_O_NOFOLLOW 0100000
#define L_O_CLOEXEC 02000000
#define L_O_SYNC 04010000

int lx_open_flags(long f) {
	int o = (int)(f & 3);
	// O_PATH: a descriptor to name a file with, which cannot be read or written; with O_NOFOLLOW a symlink's own.
	// Nothing of the kind blocks (a FIFO, hence O_NONBLOCK) or needs rights to the file. [VERIFY] on iOS
	// shortcut: a FIFO counts it as a reader, so that writers do not wait for a real one
	if (f & 010000000) return O_EVTONLY | O_NONBLOCK | O_CLOEXEC | (f & L_O_NOFOLLOW ? O_SYMLINK : 0) | (f & L_O_DIRECTORY ? O_DIRECTORY : 0);
	if (f & L_O_CREAT) o |= O_CREAT;
	if (f & L_O_EXCL) o |= O_EXCL;
	if (f & L_O_NOCTTY) o |= O_NOCTTY;
	if (f & L_O_TRUNC) o |= O_TRUNC;
	if (f & L_O_APPEND) o |= O_APPEND;
	if (f & L_O_NONBLOCK) o |= O_NONBLOCK;
	if (f & L_O_DIRECTORY) o |= O_DIRECTORY;
	if (f & L_O_NOFOLLOW) o |= O_NOFOLLOW;
	if (f & L_O_CLOEXEC) o |= O_CLOEXEC;
	if ((f & L_O_SYNC) == L_O_SYNC) o |= O_SYNC;
	else if (f & L_O_DSYNC) o |= O_DSYNC;
	return o;
}

int lx_at_flags(long f) {
	int o = 0;
	if (f & 0x100) o |= AT_SYMLINK_NOFOLLOW;
	if (f & 0x200) o |= AT_REMOVEDIR;  // same bit as AT_EACCESS on Linux; callers disambiguate
	return o;
}

int lx_dirfd(long d) { return (int)d == -100 ? AT_FDCWD : (int)d; }

struct linux_stat {
	uint64_t dev, ino;
	uint32_t mode, nlink, uid, gid;
	uint64_t rdev, pad1;
	int64_t size;
	int32_t blksize, pad2;
	int64_t blocks;
	int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
	uint32_t unused[2];
};
_Static_assert(sizeof(struct linux_stat) == 128, "linux stat");

// Host dev_t (Darwin: major << 24 | minor) -> Linux's encoding (glibc/musl major()/minor()).
uint64_t lx_dev_linux(uint64_t d) {
	uint64_t ma = (d >> 24) & 0xff, mi = d & 0xffffff;
	return (mi & 0xff) | ((ma & 0xfff) << 8) | ((mi & ~0xffull) << 12) | ((ma & ~0xfffull) << 32);
}

void lx_stat_out(const struct stat *st, void *out) {
	struct linux_stat l;
	memset(&l, 0, sizeof l);
	l.dev = lx_dev_linux((uint64_t)st->st_dev); l.ino = st->st_ino; l.mode = st->st_mode; l.nlink = st->st_nlink;
	l.uid = st->st_uid; l.gid = st->st_gid;  // fs.c meta_apply put the guest owner here (root by default)
	 l.rdev = lx_dev_linux((uint64_t)st->st_rdev); l.size = st->st_size;
	l.blksize = st->st_blksize; l.blocks = st->st_blocks;
	l.atime = st->st_atimespec.tv_sec; l.atime_ns = st->st_atimespec.tv_nsec;
	l.mtime = st->st_mtimespec.tv_sec; l.mtime_ns = st->st_mtimespec.tv_nsec;
	l.ctime = st->st_ctimespec.tv_sec; l.ctime_ns = st->st_ctimespec.tv_nsec;
	memcpy(out, &l, sizeof l);
}
