// chroot (sshd's privilege separation): paths, ".." and absolute symlinks stay inside, fork keeps it. Run as root.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)

int main(void) {
	mkdir("/tmp/jail", 0755);
	mkdir("/tmp/jail/sub", 0755);
	int f = open("/tmp/jail/inside", O_CREAT | O_WRONLY, 0644);
	CHECK(f >= 0);
	close(f);
	unlink("/tmp/jail/sub/abs");
	CHECK(!symlink("/inside", "/tmp/jail/sub/abs"));
	CHECK(chroot("/tmp/jail/inside") == -1 && errno == ENOTDIR);
	CHECK(!chdir("/tmp/jail"));
	CHECK(!chroot("."));
	char cwd[256];
	CHECK(getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/"));
	CHECK(!access("/inside", F_OK));
	CHECK(!access("/../../inside", F_OK));
	CHECK(!access("../inside", F_OK));
	CHECK(!access("/sub/abs", F_OK));
	CHECK(access("/etc/passwd", F_OK) && errno == ENOENT);
	CHECK(!chdir("/sub") && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/sub"));
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) _exit(access("/inside", F_OK) || !access("/etc/passwd", F_OK) || !getcwd(cwd, sizeof cwd) || strcmp(cwd, "/sub"));
	int st;
	CHECK(waitpid(p, &st, 0) == p && st == 0);
	puts("chroot ok");
	return 0;
}
