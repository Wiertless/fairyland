// Path names and what they may end in, O_PATH, sparse files, links to links, the working directory going away.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static volatile int at;
#define IS(call, want) do { at = __LINE__, errno = 0; long r_ = (call); int e_ = r_ < 0 ? errno : 0; if (e_ != (want)) { fails++; printf("%d %s: %ld errno %d, want %d\n", __LINE__, #call, r_, e_, want); } } while (0)
#define TRUE(x) do { at = __LINE__; if (!(x)) { fails++; printf("%d not: %s (errno %d)\n", __LINE__, #x, errno); } } while (0)

static void late(int sig) {
	(void)sig;
	char b[60];
	int n = snprintf(b, sizeof b, "paths FAIL: hangs at line %d\n", at);
	(void)!write(1, b, (size_t)n);
	_exit(1);
}

int main(void) {
	char dir[] = "/tmp/paths.XXXXXX", buf[PATH_MAX], name[300];
	struct stat st, l;
	signal(SIGALRM, late), alarm(45);
	TRUE(mkdtemp(dir) && !chdir(dir));
	IS(mkdir("d", 0755), 0);
	int f = open("f", O_CREAT | O_RDWR, 0644);
	IS(symlink("f", "sf"), 0); IS(symlink("d", "sd"), 0); IS(symlink("nowhere", "sn"), 0);
	// no name at all
	IS(stat("", &st), ENOENT); IS(open("", O_RDONLY), ENOENT); IS(access("", F_OK), ENOENT); IS(mkdir("", 0755), ENOENT);
	IS(unlink(""), ENOENT); IS(rename("f", ""), ENOENT); IS(chdir(""), ENOENT); IS(symlink("", "x"), ENOENT);
	IS(syscall(SYS_newfstatat, f, "", &st, AT_EMPTY_PATH), 0);
	// too long, and long but fine
	memset(name, 'n', 256); name[256] = 0;
	IS(stat(name, &st), ENAMETOOLONG);
	memset(buf, '/', sizeof buf); buf[0] = '.'; buf[PATH_MAX - 2] = 'f'; buf[PATH_MAX - 1] = 0;
	IS(stat(buf, &st), 0);
	char *big = malloc(PATH_MAX + 2);
	memset(big, '/', PATH_MAX + 1); big[PATH_MAX + 1] = 0;
	IS(stat(big, &st), ENAMETOOLONG);
	// a slash behind the name, "." and ".."
	IS(stat("f/", &st), ENOTDIR); IS(open("f/", O_RDONLY), ENOTDIR); IS(stat("d/", &st), 0); IS(stat("sf/", &st), ENOTDIR);
	IS(open("new/", O_CREAT | O_RDWR, 0644), EISDIR); IS(lstat("sd/", &l), 0); TRUE(S_ISDIR(l.st_mode));
	IS(mkdir("d2/", 0755), 0); IS(rename("f", "g/"), ENOTDIR); IS(rename("d2", "d3/"), 0); IS(rmdir("d3/"), 0);
	IS(stat("missing/../f", &st), ENOENT); IS(stat("d/../f", &st), 0); IS(stat("sd/../f", &st), 0);
	IS(rmdir("d/."), EINVAL); IS(rmdir("d/.."), ENOTEMPTY); IS(unlink("d/."), EISDIR); IS(rename("d/.", "e"), EBUSY);
	IS(unlink("d"), EISDIR); IS(rmdir("f"), ENOTDIR);
	IS(unlinkat(AT_FDCWD, "f", 0x10000), EINVAL); IS(syscall(SYS_readlinkat, AT_FDCWD, "sf", buf, 0), EINVAL);  // (musl hides it)
	IS(open("sn", O_CREAT | O_EXCL | O_RDWR, 0644), EEXIST);
	// a hard link to a symlink is one to the symlink itself, unless asked otherwise
	IS(link("sf", "lsf"), 0); IS(lstat("lsf", &l), 0); TRUE(S_ISLNK(l.st_mode));
	IS(linkat(AT_FDCWD, "sf", AT_FDCWD, "lf", AT_SYMLINK_FOLLOW), 0); IS(lstat("lf", &l), 0); TRUE(S_ISREG(l.st_mode));
	IS(linkat(AT_FDCWD, "f", AT_FDCWD, "lg", 0x10000), EINVAL);
	// holes: data 64 KiB..128 KiB of 1 MiB
	static char block[65536];
	memset(block, 1, sizeof block);
	TRUE(pwrite(f, block, sizeof block, 1 << 20) == sizeof block); IS(ftruncate(f, 4 << 20), 0);
	off_t d = lseek(f, 0, SEEK_DATA), h = lseek(f, 1 << 20, SEEK_HOLE);
	TRUE(d >= 0 && d <= 1 << 20 && h >= (1 << 20) + (off_t)sizeof block);
	TRUE(pread(f, buf, 1, d) == 1 && pread(f, block, 1, 1 << 20) == 1 && block[0] == 1);
	IS(lseek(f, 5 << 20, SEEK_DATA), ENXIO); IS(lseek(f, 0, 9), EINVAL);
	// O_PATH: names a file, and nothing else
	int p = open("f", O_PATH), s = open("sf", O_PATH | O_NOFOLLOW), dp = open("d", O_PATH | O_DIRECTORY);
	TRUE(p >= 0 && s >= 0 && dp >= 0);
	IS(read(p, buf, 1), EBADF); IS(write(p, "x", 1), EBADF); IS(syscall(SYS_fchmod, p, 0600), EBADF); IS(syscall(SYS_fchown, p, 0, 0), EBADF);
	IS(fstat(p, &st), 0); TRUE(st.st_size == 4 << 20); IS(fstat(s, &l), 0); TRUE(S_ISLNK(l.st_mode));
	TRUE(fcntl(p, F_GETFL) & O_PATH);
	IS(openat(dp, "x", O_CREAT | O_WRONLY, 0644), 0); IS(unlinkat(dp, "x", 0), 0); IS(fchdir(dp), 0);
	IS(mkfifo("ff", 0600), 0); { int o = open("ff", O_PATH); TRUE(o >= 0 && !close(o)); }  // does not wait for a writer
	IS(open("ff", O_WRONLY | O_NONBLOCK), ENXIO); IS(unlink("ff"), 0);
	IS(mknod("so", S_IFSOCK | 0600, 0), 0); IS(lstat("so", &l), 0); TRUE(S_ISSOCK(l.st_mode)); IS(open("so", O_RDWR), ENXIO); IS(unlink("so"), 0);
	snprintf(name, sizeof name, "/proc/self/fd/%d", p);
	IS(chmod(name, 0640), 0); IS(stat("../f", &st), 0); TRUE((st.st_mode & 07777) == 0640);  // through a /proc link
	IS(access(name, R_OK), 0); IS(utimensat(AT_FDCWD, name, NULL, 0), 0); IS(linkat(AT_FDCWD, name, AT_FDCWD, "viafd", AT_SYMLINK_FOLLOW), 0);
	IS(lstat("viafd", &l), 0); TRUE(l.st_ino == st.st_ino); IS(unlink("viafd"), 0);
	int again = open(name, O_RDWR);
	TRUE(again >= 0 && pread(again, buf, 1, 1 << 20) == 1 && buf[0] == 1);
	// the working directory under another name, and gone
	IS(rename("../d", "../moved"), 0); TRUE(getcwd(buf, sizeof buf) && !strcmp(buf + strlen(buf) - 6, "/moved"));
	IS(rmdir("../moved"), 0); IS(getcwd(buf, sizeof buf) ? 0 : -1, ENOENT); IS(open("x", O_CREAT | O_RDWR, 0600), ENOENT);
	// times, pipe and signal sets
	struct timespec bad[2] = {{0, 2000000000}, {0, 0}}, omit[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
	int pp[2];
	IS(futimens(f, bad), EINVAL); IS(utimensat(AT_FDCWD, "/not/there", omit, 0), 0); IS(utimensat(AT_FDCWD, "/", NULL, 0x10), EINVAL);
	IS(syscall(SYS_pipe2, pp, 1), EINVAL);
	IS(syscall(SYS_rt_sigaction, SIGUSR1, NULL, NULL, 4), EINVAL); IS(syscall(SYS_rt_sigprocmask, 0, NULL, NULL, 4), EINVAL);
	// waitid names the child's user
	pid_t c = fork();
	if (!c) { (void)!setuid(12345); _exit(3); }
	siginfo_t si;
	IS(waitid(P_PID, (id_t)c, &si, WEXITED), 0);
	TRUE(si.si_pid == c && si.si_status == 3 && (getuid() || si.si_uid == 12345));
	(void)!chdir("/");
	snprintf(buf, sizeof buf, "rm -rf %s", dir);
	(void)!system(buf);
	puts(fails ? "paths FAILED" : "paths ok");
	return fails != 0;
}
