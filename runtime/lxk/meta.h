// fakefs-lite: the Linux owner and the mode bits a host file cannot hold, in an xattr on it. iOS keeps every file
// owned by the app's user; files without the record read as root:root with the host mode. Used by lxk (perm.c,
// conv.c) and by the rootfs importer (untar.c).
#ifndef LX_META_H
#define LX_META_H
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

struct lx_meta { uint32_t uid, gid, extra; };  // extra: mode bits 07000; with LX_META_OWNER, the owner bits 0700 too
#define LX_META "com.fairyland.meta"
#define LX_META_OWNER 0x10000u

// The host mode of a file with guest mode `mode`. lxk itself must always get at a file (its contents and its xattr,
// which Darwin guards like the contents), so the owner can read and write it, and search a directory; the guest's own
// bits are then in the record (lx_meta_mode). shortcut: a host file has no set-id bits, Darwin refuses them.
static inline mode_t lx_host_mode(mode_t mode, int isdir) { return isdir ? (mode & 01777) | 0700 : (mode & 0777) | 0600; }

static inline void lx_meta_mode(struct lx_meta *m, mode_t mode, int isdir) {
	m->extra = mode & 07000;
	if ((lx_host_mode(mode, isdir) ^ mode) & 0700) m->extra |= LX_META_OWNER | (mode & 0700);
}

// The guest's permission bits of a file with host mode `host` and record m (zeroed: no record)
static inline mode_t lx_meta_perm(mode_t host, const struct lx_meta *m, int isdir) {
	mode_t mode = (host & 0777) | (m->extra & 07000) | (isdir ? host & 01000 : 0);
	return m->extra & LX_META_OWNER ? (mode & ~0700) | (m->extra & 0700) : mode;
}

// -> 1 and *m, or 0 and *m zeroed. fd >= 0, else path (nofollow: the symlink itself)
static inline int lx_meta_read(int fd, const char *path, int nofollow, struct lx_meta *m) {
	ssize_t n = fd >= 0 ? fgetxattr(fd, LX_META, m, sizeof *m, 0, 0)
	                    : getxattr(path, LX_META, m, sizeof *m, 0, nofollow ? XATTR_NOFOLLOW : 0);
	if (n == (ssize_t)sizeof *m) return 1;
	*m = (struct lx_meta){0, 0, 0};
	return 0;
}

// -> 0, or -1 with errno. The default record is removed.
static inline int lx_meta_write(int fd, const char *path, int nofollow, const struct lx_meta *m) {
	int flags = nofollow ? XATTR_NOFOLLOW : 0;
	if (!m->uid && !m->gid && !m->extra)
		return (fd >= 0 ? fremovexattr(fd, LX_META, 0) : removexattr(path, LX_META, flags)) && errno != ENOATTR ? -1 : 0;
	return fd >= 0 ? fsetxattr(fd, LX_META, m, sizeof *m, 0, 0) : setxattr(path, LX_META, m, sizeof *m, 0, flags);
}

// lstat, and whether the file has any xattr (getxattr for one that is not there costs four times the rest), in one call.
// A symlink on the way to the file is not followed: ELOOP. fd >= 0: of that file.
// -> 1 it has none, 0 it may have, -1 (EINVAL: this file system cannot say, or not a file, directory or symlink)
static inline int lx_stat_x(int fd, const char *path, struct stat *st) {
	struct __attribute__((packed, aligned(4))) {
		uint32_t len;
		attribute_set_t got;
		int32_t dev;
		uint32_t type;
		struct timespec born, mod, chg, acc;
		uint32_t uid, gid, mode, flags;
		uint64_t ino;
		union {
			struct __attribute__((packed, aligned(4))) { uint32_t links; int64_t alloc; uint32_t io, dev; int64_t size; uint64_t ext; } f;
			struct __attribute__((packed, aligned(4))) { uint32_t entries; int64_t alloc; uint32_t io; int64_t size; uint64_t ext; } d;
		} u;
	} a;
	struct attrlist l = {.bitmapcount = ATTR_BIT_MAP_COUNT,
		.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME |
		              ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_FILEID,
		.dirattr = ATTR_DIR_ENTRYCOUNT | ATTR_DIR_ALLOCSIZE | ATTR_DIR_IOBLOCKSIZE | ATTR_DIR_DATALENGTH,
		.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_ALLOCSIZE | ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DEVTYPE | ATTR_FILE_DATALENGTH,
		.forkattr = ATTR_CMNEXT_EXT_FLAGS};
	unsigned opt = FSOPT_NOFOLLOW | FSOPT_NOFOLLOW_ANY | FSOPT_ATTR_CMN_EXTENDED | FSOPT_PACK_INVAL_ATTRS;
	if (fd >= 0 ? fgetattrlist(fd, &l, &a, sizeof a, opt & ~(unsigned)(FSOPT_NOFOLLOW | FSOPT_NOFOLLOW_ANY)) : getattrlistat(AT_FDCWD, path, &l, &a, sizeof a, opt)) return -1;
	int dir = a.type == 2 /* VDIR */;
	size_t want = (size_t)((char *)&a.u - (char *)&a) + (dir ? sizeof a.u.d : sizeof a.u.f);
	if ((a.type != 1 && !dir && a.type != 5 /* VREG, VLNK */) || a.len != want || (a.got.commonattr & l.commonattr) != l.commonattr ||
	    (dir ? a.got.dirattr != l.dirattr : a.got.fileattr != l.fileattr)) { errno = EINVAL; return -1; }
	memset(st, 0, sizeof *st);
	st->st_dev = a.dev;
	st->st_mode = (mode_t)((a.mode & 07777) | (dir ? S_IFDIR : a.type == 5 ? S_IFLNK : S_IFREG));
	st->st_nlink = (nlink_t)(dir ? a.u.d.entries + 2 : a.u.f.links);
	st->st_ino = a.ino;
	st->st_uid = a.uid, st->st_gid = a.gid;
	st->st_atimespec = a.acc, st->st_mtimespec = a.mod, st->st_ctimespec = a.chg, st->st_birthtimespec = a.born;
	st->st_size = dir ? a.u.d.size : a.u.f.size;
	st->st_blocks = (dir ? a.u.d.alloc : a.u.f.alloc) / 512;
	st->st_blksize = (blksize_t)(dir ? a.u.d.io : a.u.f.io);
	st->st_flags = a.flags;
	return a.got.forkattr & ATTR_CMNEXT_EXT_FLAGS && (dir ? a.u.d.ext : a.u.f.ext) & EF_NO_XATTRS;
}
#endif
