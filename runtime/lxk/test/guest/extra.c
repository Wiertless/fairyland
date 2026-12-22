// lxk extra syscalls: memfd, copy_file_range, sendfile, statx, statfs, close_range, fallocate, renameat2, pselect6.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sendfile.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)

int main(void) {
	int m = syscall(SYS_memfd_create, "t", 1);
	CHECK(m >= 0);
	CHECK(write(m, "hello world", 11) == 11);
	char *p = mmap(0, 16384, PROT_READ, MAP_SHARED, m, 0);
	CHECK(p != MAP_FAILED && !memcmp(p, "hello world", 11));

	int m2 = syscall(SYS_memfd_create, "u", 0);
	long off = 6;
	CHECK(syscall(SYS_copy_file_range, m, &off, m2, NULL, 5, 0) == 5 && off == 11);
	char b[8] = {0};
	CHECK(pread(m2, b, 5, 0) == 5 && !strcmp(b, "world"));
	// not from directories, into pipes or onto itself
	int dfd = open("/", O_RDONLY), pp[2];
	long to = 3;
	CHECK(syscall(SYS_copy_file_range, dfd, NULL, m2, NULL, 5, 0) == -1 && errno == EISDIR && !pipe(pp));
	CHECK(syscall(SYS_copy_file_range, m, NULL, pp[1], NULL, 5, 0) == -1 && errno == EINVAL);
	off = 0;
	CHECK(syscall(SYS_copy_file_range, m, &off, m, &to, 5, 0) == -1 && errno == EINVAL && off == 0);
	close(dfd), close(pp[0]), close(pp[1]);
	off = 0;
	CHECK(sendfile(m2, m, &off, 5) == 5 && off == 5);

	struct statx sx;
	CHECK(syscall(SYS_statx, m, "", AT_EMPTY_PATH, 0x7ff, &sx) == 0);
	CHECK(sx.stx_size == 11 && S_ISREG(sx.stx_mode));
	CHECK(syscall(SYS_statx, AT_FDCWD, "/nonexistent", 0, 0x7ff, &sx) == -1 && errno == ENOENT);

	struct statfs sf;
	CHECK(statfs("/", &sf) == 0 && sf.f_bsize > 0 && fstatfs(m, &sf) == 0);

	CHECK(syscall(SYS_fallocate, m, 0, 0, 20000) == 0);
	CHECK(lseek(m, 0, SEEK_END) == 20000);

	CHECK(syscall(SYS_memfd_create, "x", 0x80) == -1 && errno == EINVAL);

	unlink("/tmp/ra"); unlink("/tmp/rb");
	close(open("/tmp/ra", O_CREAT | O_WRONLY, 0644)); close(open("/tmp/rb", O_CREAT | O_WRONLY, 0644));
	CHECK(syscall(SYS_renameat2, AT_FDCWD, "/tmp/ra", AT_FDCWD, "/tmp/rb", 1) == -1 && errno == EEXIST);
	CHECK(syscall(SYS_renameat2, AT_FDCWD, "/tmp/ra", AT_FDCWD, "/tmp/rb", 2) == 0);
	unlink("/tmp/ra"); unlink("/tmp/rb");

	int pf[2];
	CHECK(pipe(pf) == 0);
	fd_set rs; FD_ZERO(&rs); FD_SET(pf[0], &rs);
	struct timeval tv = {0, 1000};
	CHECK(select(pf[0] + 1, &rs, NULL, NULL, &tv) == 0);
	CHECK(write(pf[1], "x", 1) == 1);
	FD_ZERO(&rs); FD_SET(pf[0], &rs);
	CHECK(select(pf[0] + 1, &rs, NULL, NULL, &tv) == 1 && FD_ISSET(pf[0], &rs));

	CHECK(syscall(SYS_close_range, pf[0], pf[1], 0) == 0);
	CHECK(fcntl(pf[0], F_GETFD) == -1 && errno == EBADF && fcntl(pf[1], F_GETFD) == -1);
	CHECK(fcntl(m, F_GETFD) >= 0);
	puts("extra ok");
	return 0;
}
