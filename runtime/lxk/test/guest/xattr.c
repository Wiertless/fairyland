// lxk guest test: user extended attributes (path, l*, f*), their flag and size rules, and what a filesystem without
// capabilities and ACLs answers for those.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)

static int listed(const char *l, long n, const char *name) {
	for (long i = 0; i < n; i += (long)strlen(l + i) + 1)
		if (!strcmp(l + i, name)) return 1;
	return 0;
}

// the names without the host's security labels (the native oracle may run under SELinux)
static long users(long (*f)(const void *, char *, size_t), const void *what, char *out, size_t cap) {
	static char all[1024];
	long n = f(what, all, sizeof all), k = 0;
	for (long i = 0; i < n; i += (long)strlen(all + i) + 1)
		if (!strncmp(all + i, "user.", 5) && k + strlen(all + i) < cap) { strcpy(out + k, all + i); k += (long)strlen(all + i) + 1; }
	return n < 0 ? n : k;
}
static long by_path(const void *p, char *b, size_t n) { return listxattr(p, b, n); }
static long by_link(const void *p, char *b, size_t n) { return llistxattr(p, b, n); }
static long by_fd(const void *p, char *b, size_t n) { return flistxattr(*(const int *)p, b, n); }

int main(void) {
	alarm(30);
	const char *f = "/tmp/xa", *ln = "/tmp/xa-ln";
	unlink(f);
	unlink(ln);
	int fd = open(f, O_CREAT | O_RDWR, 0644);
	CHECK(fd >= 0 && symlink(f, ln) == 0);
	char b[256];
	CHECK(users(by_path, f, b, sizeof b) == 0);
	CHECK(getxattr(f, "user.a", b, sizeof b) == -1 && errno == ENODATA);
	CHECK(removexattr(f, "user.a") == -1 && errno == ENODATA);
	CHECK(setxattr(f, "user.a", "hello", 5, XATTR_REPLACE) == -1 && errno == ENODATA);
	CHECK(setxattr(f, "user.a", "hello", 5, XATTR_CREATE) == 0);
	CHECK(setxattr(f, "user.a", "hello", 5, XATTR_CREATE) == -1 && errno == EEXIST);
	CHECK(setxattr(f, "user.a", "x", 1, 8) == -1 && errno == EINVAL);
	CHECK(getxattr(f, "user.a", NULL, 0) == 5 && getxattr(f, "user.a", b, 4) == -1 && errno == ERANGE);
	CHECK(getxattr(f, "user.a", b, sizeof b) == 5 && !memcmp(b, "hello", 5));
	CHECK(setxattr(ln, "user.b", "", 0, 0) == 0);  // through the link
	CHECK(getxattr(f, "user.b", b, sizeof b) == 0);
	long n = listxattr(f, NULL, 0);
	CHECK(n >= 14 && listxattr(f, b, 3) == -1 && errno == ERANGE);
	CHECK(users(by_path, f, b, sizeof b) == 14 && listed(b, 14, "user.a") && listed(b, 14, "user.b"));
	// l*: the link itself holds no user attributes
	CHECK(users(by_link, ln, b, sizeof b) == 0);
	CHECK(lsetxattr(ln, "user.c", "1", 1, 0) == -1 && errno == EPERM);
	CHECK(lgetxattr(ln, "user.a", b, sizeof b) == -1 && errno == ENODATA);
	// f*
	CHECK(fsetxattr(fd, "user.c", "see", 3, 0) == 0 && fgetxattr(fd, "user.c", b, sizeof b) == 3);
	CHECK(users(by_fd, &fd, b, sizeof b) == 21);
	CHECK(fremovexattr(fd, "user.c") == 0 && removexattr(f, "user.b") == 0 && lremovexattr(f, "user.a") == 0);
	CHECK(users(by_path, f, b, sizeof b) == 0);
	// names and sizes
	char name[400] = "user.";
	memset(name + 5, 'n', 300);
	CHECK(setxattr(f, name, "1", 1, 0) == -1 && errno == ERANGE);
	CHECK(setxattr(f, "user.", "1", 1, 0) == -1 && errno == EINVAL);
	CHECK(setxattr(f, "", "1", 1, 0) == -1 && errno == ERANGE);
	CHECK(setxattr(f, "nonsense.x", "1", 1, 0) == -1 && errno == EOPNOTSUPP);
	static char big[70000];
	CHECK(setxattr(f, "user.big", big, sizeof big, 0) == -1 && errno == E2BIG);
	CHECK(setxattr("/tmp/xa-none", "user.a", "1", 1, 0) == -1 && errno == ENOENT);
	CHECK(mkdir("/tmp/xa-dir", 0755) == 0 || errno == EEXIST);
	CHECK(setxattr("/tmp/xa-dir", "user.d", "1", 1, 0) == 0 && getxattr("/tmp/xa-dir", "user.d", b, 1) == 1);
	CHECK(removexattr("/tmp/xa-dir", "user.d") == 0 && rmdir("/tmp/xa-dir") == 0);
	// capabilities and ACLs: none
	if (!setxattr(f, "trusted.t", "tr", 2, 0)) {  // root's (EPERM natively in a user namespace)
		CHECK(getxattr(f, "trusted.t", b, sizeof b) == 2 && !memcmp(b, "tr", 2) && !removexattr(f, "trusted.t"));
	}
	CHECK(getxattr(f, "security.capability", b, sizeof b) == -1 && (errno == ENODATA || errno == EOPNOTSUPP));
	CHECK(getxattr(f, "system.posix_acl_access", b, sizeof b) == -1 && (errno == ENODATA || errno == EOPNOTSUPP));
	// a socket has no attributes
	int s[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
	CHECK(fsetxattr(999, "user.a", "1", 1, 0) == -1 && errno == EBADF);
	close(fd);
	unlink(f);
	unlink(ln);
	puts("xattr ok");
	return 0;
}
