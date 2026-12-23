// mount -o ro: nothing under it can be changed, by this process or others, until it is remounted. (root; natively in
// `unshare -rm`)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define IS(call, want) do { errno = 0; long r_ = (call); int e_ = r_ < 0 ? errno : 0; if (e_ != (want)) { fails++; printf("%d %s: %ld errno %d, want %d\n", __LINE__, #call, r_, e_, want); } } while (0)

static void refused(void) {
	IS(mkdir("new", 0755), EROFS); IS(open("new", O_CREAT | O_RDWR, 0644), EROFS); IS(open("f", O_RDWR), EROFS);
	IS(open("f", O_RDONLY | O_TRUNC), EROFS); IS(open("f", O_RDONLY | O_CREAT, 0644), 0); IS(open("no", O_RDWR), ENOENT);
	IS(mkdir("d", 0755), EEXIST); IS(rmdir("d"), EROFS); IS(unlink("f"), EROFS); IS(rename("f", "g"), EROFS);
	IS(symlink("x", "new"), EROFS); IS(link("f", "new"), EROFS); IS(mkfifo("new", 0644), EROFS);
	IS(chmod("f", 0600), EROFS); IS(chown("f", 1, 1), EROFS); IS(truncate("f", 0), EROFS); IS(utimensat(AT_FDCWD, "f", NULL, 0), EROFS);
	IS(access("f", W_OK), EROFS); IS(access("f", R_OK), 0); IS(access(".", W_OK), EROFS);
	int f = open("f", O_RDONLY);
	IS(fchmod(f, 0600), EROFS); IS(fchown(f, 1, 1), EROFS); IS(futimens(f, NULL), EROFS);
	close(f);
}

int main(void) {
	char dir[] = "/tmp/romount.XXXXXX";
	if (!mkdtemp(dir)) return 1;
	if (mount("none", dir, "tmpfs", 0, "mode=755")) { printf("romount ok (no mounts here: %s)\n", strerror(errno)); return 0; }
	IS(chdir(dir), 0); IS(open("f", O_CREAT | O_RDWR, 0644), 0); IS(mkdir("d", 0755), 0);
	for (int f = 3; f < 10; f++) close(f);
	IS(mount("none", dir, "tmpfs", MS_REMOUNT | MS_RDONLY, NULL), 0);
	refused();
	for (int how = 0; how < 2; how++) {  // a child made before the mount changes, one made after
		int p[2], ws = 0;
		(void)!pipe(p);
		if (how) IS(mount("none", dir, "tmpfs", MS_REMOUNT, NULL), 0);
		if (!fork()) {
			char c;
			close(p[1]);
			(void)!read(p[0], &c, 1);
			refused();
			_exit(fails != 0);
		}
		if (how) IS(mount("none", dir, "tmpfs", MS_REMOUNT | MS_RDONLY, NULL), 0);
		close(p[0]), close(p[1]);
		wait(&ws);
		if (ws) fails++, printf("child %d: %#x\n", how, ws);
	}
	IS(mount("none", dir, "tmpfs", MS_REMOUNT, NULL), 0);
	// a mount point is busy, and nothing is renamed or linked into another mount
	char out[64];
	snprintf(out, sizeof out, "%s.out", dir);
	IS(rmdir(dir), EBUSY); IS(rename("f", out), EXDEV); IS(link("f", out), EXDEV); IS(rename("f", "g"), 0); IS(rename("g", "f"), 0);
	IS(mkdir("new", 0755), 0); IS(unlink("f"), 0); IS(rmdir("new"), 0); IS(rmdir("d"), 0);
	for (int f = 3; f < 20; f++) close(f);
	IS(chdir("/"), 0); IS(umount(dir), 0); IS(rmdir(dir), 0);
	// a core-dumping signal says so once RLIMIT_CORE allows a dump
	struct rlimit rl = {1 << 20, RLIM_INFINITY};
	int ws = 0;
	if (!setrlimit(RLIMIT_CORE, &rl)) {
		if (!fork()) { (void)!chdir("/proc"); abort(); }
		wait(&ws);
		if (!WIFSIGNALED(ws) || (!WCOREDUMP(ws) && getppid() == 1)) fails++, printf("abort: %#x\n", ws);
	}
	puts(fails ? "romount FAILED" : "romount ok");
	return fails != 0;
}
