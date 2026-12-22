// fakefs-lite: the Linux owner and the mode bits a host file cannot hold, in an xattr on it. iOS keeps every file
// owned by the app's user; files without the record read as root:root with the host mode. Used by lxk (perm.c,
// conv.c) and by the rootfs importer (untar.c).
#ifndef LX_META_H
#define LX_META_H
#include <errno.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/xattr.h>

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
#endif
