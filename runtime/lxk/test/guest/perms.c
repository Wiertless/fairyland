// File permissions as Linux: DAC on every path component with fsuid/fsgid and supplementary groups, access() with
// real ids, owners of new files, setgid and sticky directories, chmod/chown/utimensat rules, set-id bits dropped
// by writes, root's bypass, other users' /proc entries. Run as root; works in /tmp/perms.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("perms: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)
#define ERR(c, e) do { errno = 0; long r_ = (long)(c); if (r_ != -1 || errno != (e)) { printf("perms: FAIL %s: %ld errno %d, want %s (line %d)\n", #c, r_, errno, #e, __LINE__); fflush(stdout); _exit(1); } } while (0)

enum { U = 1000, G = 1000, SUPP = 2000, OTHER = 3000 };

static void put(const char *p, const char *text, mode_t mode, uid_t u, gid_t g) {
	unlink(p);
	int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
	CHECK(!fchown(fd, u, g) && !fchmod(fd, mode) && !close(fd));
}
static void dir(const char *p, mode_t mode, uid_t u, gid_t g) {
	CHECK(!mkdir(p, 0700) && !chown(p, u, g) && !chmod(p, mode));
}
static int can(const char *p, int flags) {
	int fd = open(p, flags);
	if (fd < 0) return 0;
	close(fd);
	return 1;
}
static unsigned mode_of(const char *p) {
	struct stat st;
	CHECK(!lstat(p, &st));
	return st.st_mode & 07777;
}
static void owner(const char *p, uid_t u, gid_t g) {
	struct stat st;
	CHECK(!lstat(p, &st));
	if (st.st_uid != u || st.st_gid != g) { printf("perms: FAIL owner of %s: %u %u, want %u %u\n", p, st.st_uid, st.st_gid, u, g); fflush(stdout); _exit(1); }
}
// fn in a child running as U:G with the supplementary group SUPP
static void as_user(void (*fn)(void)) {
	fflush(stdout);
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) {
		gid_t s = SUPP;
		CHECK(!setgroups(1, &s) && !setresgid(G, G, G) && !setresuid(U, U, U));
		fn();
		_exit(0);
	}
	int ws;
	CHECK(waitpid(p, &ws, 0) == p);
	if (!WIFEXITED(ws) || WEXITSTATUS(ws)) exit(1);
}

static int sock_at(const char *p, int do_bind) {
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(s >= 0);
	int r = do_bind ? bind(s, (struct sockaddr *)&a, sizeof a) : connect(s, (struct sockaddr *)&a, sizeof a);
	if (!r && do_bind) CHECK(!listen(s, 4));
	if (r) { int e = errno; close(s); errno = e; return -1; }
	return s;
}

static void search_and_classes(void) {
	struct stat st;
	// search permission on every component, also through symlinks and ".."
	ERR(stat("closed/f", &st), EACCES);
	ERR(stat("closed/missing", &st), EACCES);
	ERR(stat("to-closed", &st), EACCES);
	ERR(stat("closed/../pub", &st), EACCES);
	ERR(open("closed/f", O_RDONLY), EACCES);
	ERR(chdir("closed"), EACCES);
	CHECK(!lstat("closed", &st) && !stat("noread/f", &st) && can("noread/f", O_RDONLY));  // --x: search only
	ERR(open("noread", O_RDONLY | O_DIRECTORY), EACCES);
	// one class applies: the owner's even when others could more
	ERR(open("mine-007", O_RDONLY), EACCES);
	ERR(open("group-707", O_RDONLY), EACCES);  // SUPP group
	CHECK(can("group-640", O_RDONLY));
	ERR(open("group-640", O_WRONLY), EACCES);
	ERR(open("group-640", O_RDONLY | O_TRUNC), EACCES);
	CHECK(can("pub", O_RDONLY));
	ERR(open("pub", O_RDWR), EACCES);
	ERR(open("secret", O_RDONLY), EACCES);
	ERR(open("pub", O_WRONLY | O_CREAT, 0644), EACCES);
	CHECK(can("pub", O_RDONLY | O_CREAT));  // exists: no write access to the directory needed
	ERR(open("pub", O_RDONLY | O_CREAT | O_EXCL, 0644), EEXIST);
	ERR(open("new", O_WRONLY | O_CREAT, 0644), EACCES);
	ERR(mkdir("newdir", 0755), EACCES);
	ERR(mkdir("closed", 0755), EEXIST);
	ERR(symlink("x", "newlink"), EACCES);
	ERR(mkfifo("newfifo", 0644), EACCES);
	ERR(link("pub", "newhard"), EPERM);  // fs.protected_hardlinks (Alpine sets it): not the owner, no write
	ERR(link("writable", "newhard"), EACCES);
	ERR(unlink("pub"), EACCES);
	ERR(unlink("missing"), ENOENT);
	ERR(rmdir("empty"), EACCES);
	ERR(rename("pub", "pub2"), EACCES);
	ERR(truncate("pub", 0), EACCES);
	CHECK(inotify_init1(0) >= 0);
	int in = inotify_init1(0);
	ERR(inotify_add_watch(in, "secret", IN_MODIFY), EACCES);
	close(in);
	// devices, sockets
	ERR(mknod("work/null", S_IFCHR | 0666, makedev(1, 3)), EPERM);
	ERR(sock_at("root-sock", 0), EACCES);  // connect needs write on the socket
	int s = sock_at("open-sock", 0);
	CHECK(s >= 0);
	close(s);
	ERR(sock_at("sock", 1), EACCES);
}

static void exec_rights(void) {
	ERR(execl("noexec", "noexec", (char *)0), EACCES);
	ERR(execl("exec-700", "exec-700", (char *)0), EACCES);
	ERR(open("exec-711", O_RDONLY), EACCES);
	fflush(stdout);
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) { execl("exec-711", "exec-711", "exit7", (char *)0); _exit(errno); }  // exec needs no read access
	int ws;
	CHECK(waitpid(p, &ws, 0) == p && WIFEXITED(ws) && WEXITSTATUS(ws) == 7);
	CHECK(access("pub", R_OK) == 0 && access("pub", F_OK) == 0);
	ERR(access("pub", W_OK), EACCES);
	ERR(access("pub", X_OK), EACCES);
	CHECK(!access("exec-711", X_OK));
	ERR(access("exec-700", X_OK), EACCES);
	ERR(access("closed/f", F_OK), EACCES);
}

static void creating(void) {
	struct stat st;
	umask(022);
	int fd = open("work/f", O_WRONLY | O_CREAT, 0666);
	CHECK(fd >= 0 && !fstat(fd, &st) && st.st_uid == U && st.st_gid == G && (st.st_mode & 07777) == 0644);
	close(fd);
	owner("work/f", U, G);
	CHECK(!mkdir("work/d", 0777) && !symlink("f", "work/l") && !mkfifo("work/p", 0666) && !mknod("work/r", S_IFREG | 0600, 0));
	owner("work/d", U, G);
	owner("work/l", U, G);
	owner("work/p", U, G);
	owner("work/r", U, G);
	CHECK(mode_of("work/d") == 0755 && mode_of("work/p") == 0644);
	CHECK(!chmod("work/p", 0600) && mode_of("work/p") == 0600);
	int s = sock_at("work/sock", 1);
	CHECK(s >= 0);
	owner("work/sock", U, G);
	CHECK(!chmod("work/sock", 0600) && mode_of("work/sock") == 0600);
	int c = sock_at("work/sock", 0);
	CHECK(c >= 0);
	close(c);
	close(s);
	// a read-only file: written through the fd that made it, not opened again for writing
	fd = open("work/ro", O_WRONLY | O_CREAT | O_EXCL, 0400);
	CHECK(fd >= 0 && write(fd, "x", 1) == 1 && !close(fd));
	CHECK(mode_of("work/ro") == 0400 && can("work/ro", O_RDONLY));
	ERR(open("work/ro", O_WRONLY), EACCES);
	CHECK(!chmod("work/ro", 0) && mode_of("work/ro") == 0);
	ERR(open("work/ro", O_RDONLY), EACCES);
	CHECK(!chmod("work/ro", 0200) && can("work/ro", O_WRONLY) && !can("work/ro", O_RDONLY) && mode_of("work/ro") == 0200);
	CHECK(!mkdir("work/dro", 0500) && mode_of("work/dro") == 0500);
	ERR(open("work/dro/f", O_WRONLY | O_CREAT, 0644), EACCES);
	CHECK(!chmod("work/dro", 0) && mode_of("work/dro") == 0);
	ERR(stat("work/dro/.", &st), EACCES);
	CHECK(!chmod("work/dro", 0700) && !rmdir("work/dro"));
	// setgid directory: the group is the directory's, subdirectories keep the bit
	fd = open("sgid/f", O_WRONLY | O_CREAT, 0644);
	CHECK(fd >= 0 && !close(fd) && !mkdir("sgid/d", 0755));
	owner("sgid/f", U, OTHER);
	owner("sgid/d", U, OTHER);
	CHECK(mode_of("sgid/d") == 02755);
	// sticky directory
	ERR(unlink("sticky/theirs"), EPERM);
	ERR(rename("sticky/theirs", "sticky/x"), EPERM);
	CHECK(!rename("sticky/mine", "sticky/mine2"));
	ERR(rename("sticky/mine2", "sticky/theirs"), EPERM);
	CHECK(!unlink("sticky/mine2"));
	CHECK(!symlink("theirs", "sticky/mylink") && !unlink("sticky/mylink"));
}

static void attributes(void) {
	ERR(chmod("pub", 0666), EPERM);
	ERR(chown("pub", U, -1), EPERM);
	ERR(chown("pub", -1, G), EPERM);
	CHECK(!chown("pub", -1, -1));
	ERR(chown("work/f", OTHER, -1), EPERM);
	CHECK(!chown("work/f", U, -1) && !chown("work/f", -1, SUPP));
	owner("work/f", U, SUPP);
	ERR(chown("work/f", -1, OTHER), EPERM);
	CHECK(!chmod("work/f", 06755) && mode_of("work/f") == 06755);
	CHECK(!chown("work/f", -1, G) && mode_of("work/f") == 0755);  // chown drops set-id bits
	// a file of a group the caller is not in: chmod cannot set setgid
	CHECK(!chmod("foreign-group", 02755) && mode_of("foreign-group") == 0755);
	// writing drops them too
	CHECK(mode_of("suid-rw") == 06777);
	int fd = open("suid-rw", O_WRONLY);
	CHECK(fd >= 0 && mode_of("suid-rw") == 06777 && write(fd, "x", 1) == 1 && !close(fd));
	CHECK(mode_of("suid-rw") == 0777);
	CHECK(!truncate("suid-trunc", 0) && mode_of("suid-trunc") == 0777);
	// times: "now" with write access or ownership, given times only the owner
	ERR(utimensat(AT_FDCWD, "pub", NULL, 0), EACCES);
	CHECK(!utimensat(AT_FDCWD, "writable", NULL, 0));
	struct timespec ts[2] = {{1000, 0}, {1000, 0}};
	ERR(utimensat(AT_FDCWD, "writable", ts, 0), EPERM);
	CHECK(!utimensat(AT_FDCWD, "work/f", ts, 0));
}

// a pty belongs to whoever opened it (group tty), until root chowns it (login)
static void ptys(void) {
	struct stat st;
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	CHECK(m >= 0 && !grantpt(m) && !unlockpt(m));
	char *p = ptsname(m);
	CHECK(p && !stat(p, &st) && st.st_uid == U && (st.st_mode & 07777) == 0620);
	int s = open(p, O_RDWR | O_NOCTTY);
	CHECK(s >= 0 && !fstat(s, &st) && st.st_uid == U);
	CHECK(!chmod(p, 0600) && !stat(p, &st) && (st.st_mode & 07777) == 0600);
	ERR(chown(p, OTHER, -1), EPERM);
	close(s);
	close(m);
}

static void chowned_pty(void) {
	struct stat st;
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	CHECK(m >= 0 && !grantpt(m) && !unlockpt(m));
	char *p = ptsname(m);
	CHECK(p && !chown(p, U, G) && !stat(p, &st) && st.st_uid == U && st.st_gid == G);
	int s = open(p, O_RDWR | O_NOCTTY);
	CHECK(s >= 0 && !fchown(s, OTHER, -1) && !fstat(s, &st) && st.st_uid == OTHER && st.st_gid == G);
	close(s);
	close(m);
}

// capabilities can always be given up (setpriv applies empty sets), never gained
static void caps(void) {
	struct { uint32_t version; int pid; } h = {0x20080522, 0};  // linux/capability.h is not in musl
	struct { uint32_t effective, permitted, inheritable; } d[2] = {0};
	CHECK(!syscall(SYS_capset, &h, d));
	d[0].permitted = d[0].effective = 1;
	ERR(syscall(SYS_capset, &h, d), EPERM);
}

static void proc_of_others(void) {
	char p[64], t[256];
	pid_t pp = getppid();  // root
	snprintf(p, sizeof p, "/proc/%d/environ", pp);
	ERR(open(p, O_RDONLY), EACCES);
	snprintf(p, sizeof p, "/proc/%d/exe", pp);
	ERR(readlink(p, t, sizeof t), EACCES);
	snprintf(p, sizeof p, "/proc/%d/cwd", pp);
	ERR(readlink(p, t, sizeof t), EACCES);
	snprintf(p, sizeof p, "/proc/%d/fd", pp);
	ERR(open(p, O_RDONLY | O_DIRECTORY), EACCES);
	snprintf(p, sizeof p, "/proc/%d/status", pp);
	CHECK(can(p, O_RDONLY));
	CHECK(readlink("/proc/self/exe", t, sizeof t) > 0);
	// (its own environ is closed to it too on Linux: not dumpable after setresuid without exec; lxk does not model that)
}

// Four processes of one user make the same directories and use them at once: they are theirs from the first moment
static void together(void) {
	for (int k = 0; k < 4; k++) {
		if (fork()) continue;
		if (setgid(G) || setuid(U)) _exit(2);
		for (int i = 0; i < 400; i++) {
			char d[64], f[80];
			snprintf(d, sizeof d, "work/r%d", i), snprintf(f, sizeof f, "%s/%d", d, k);
			if (mkdir(d, 0700) && errno != EEXIST) { printf("perms: FAIL mkdir %s (errno %d)\n", d, errno); _exit(3); }
			if (mkdir(f, 0700)) { printf("perms: FAIL mkdir %s (errno %d)\n", f, errno); fflush(stdout); _exit(4); }
		}
		_exit(0);
	}
	for (int k = 0, st; k < 4; k++) CHECK(wait(&st) > 0 && st == 0);
	CHECK(!system("rm -rf work/r*"));
}

int main(int argc, char **argv) {
	if (argc > 1 && !strcmp(argv[1], "exit7")) return 7;
	CHECK(getuid() == 0);
	umask(022);
	CHECK(!system("rm -rf /tmp/perms"));
	dir("/tmp/perms", 0755, 0, 0);
	char self[512];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
	CHECK(n > 0);
	self[n] = 0;
	CHECK(!chdir("/tmp/perms"));
	dir("closed", 0700, 0, 0);
	put("closed/f", "x", 0666, 0, 0);
	CHECK(!symlink("closed/f", "to-closed"));
	dir("noread", 0711, 0, 0);
	put("noread/f", "x", 0644, 0, 0);
	dir("empty", 0777, 0, 0);
	dir("work", 0755, U, G);
	together();
	dir("sgid", 02777, 0, OTHER);
	dir("sticky", 01777, 0, 0);
	put("sticky/theirs", "x", 0666, 0, 0);
	put("sticky/mine", "x", 0644, U, G);
	put("pub", "x", 0644, 0, 0);
	put("secret", "x", 0600, 0, 0);
	put("mine-007", "x", 0007, U, G);
	put("group-707", "x", 0707, 0, SUPP);
	put("group-640", "x", 0640, 0, SUPP);
	put("foreign-group", "x", 0755, U, OTHER);
	put("suid-rw", "x", 06777, 0, 0);
	put("suid-trunc", "xx", 06777, 0, 0);
	put("writable", "x", 0666, 0, 0);
	char cmd[1200];
	snprintf(cmd, sizeof cmd, "cp %s exec-711 && chmod 711 exec-711 && cp %s exec-700 && chmod 700 exec-700", self, self);
	CHECK(!system(cmd));
	put("noexec", "#!/bin/sh\n", 0644, 0, 0);
	int rs = sock_at("root-sock", 1), os = sock_at("open-sock", 1);
	CHECK(rs >= 0 && os >= 0 && !chmod("root-sock", 0700) && !chmod("open-sock", 0777));

	as_user(search_and_classes);
	as_user(exec_rights);
	as_user(creating);
	as_user(attributes);
	as_user(proc_of_others);
	as_user(ptys);
	as_user(caps);
	chowned_pty();

	// root: no checks, but executing needs one x bit
	put("zero", "x", 0, U, G);
	CHECK(mode_of("zero") == 0 && can("zero", O_RDWR) && !access("zero", R_OK | W_OK));
	ERR(access("zero", X_OK), EACCES);
	ERR(execl("noexec", "noexec", (char *)0), EACCES);
	CHECK(!chmod("closed", 0) && can("closed/f", O_RDWR) && !access("closed", X_OK) && mode_of("closed") == 0);
	// root in a setgid directory: the directory's group
	put("sgid/r0", "x", 0644, -1, -1);
	owner("sgid/r0", 0, OTHER);
	CHECK(!mkdir("sgid/rd", 0755) && mode_of("sgid/rd") == 02755);
	owner("sgid/rd", 0, OTHER);
	// chown by root drops set-id bits too, setgid without group execute stays
	put("s1", "x", 06755, 0, 0);
	CHECK(!chown("s1", U, G) && mode_of("s1") == 0755);
	put("s2", "x", 02644, 0, 0);
	CHECK(!chown("s2", U, G) && mode_of("s2") == 02644);
	// access() asks for the real ids, AT_EACCESS and open() for the effective ones; setfsuid moves file access only
	CHECK(!setresuid(U, 0, 0));
	ERR(access("secret", R_OK), EACCES);
	CHECK(!faccessat(AT_FDCWD, "secret", R_OK, AT_EACCESS) && can("secret", O_RDONLY));
	CHECK(!setresuid(0, 0, 0));
	setfsuid(U);
	ERR(open("secret", O_RDONLY), EACCES);
	CHECK(geteuid() == 0);
	setfsuid(0);
	CHECK(can("secret", O_RDONLY));
	// a tmpfs's root is what its options say (elogind's /run/user/N); skipped where mounting is not allowed
	dir("tmpfs", 0755, 0, 0);
	if (!mount("tmpfs", "tmpfs", "tmpfs", 0, "uid=1000,gid=1000,mode=700")) {
		owner("tmpfs", U, G);
		CHECK(mode_of("tmpfs") == 0700 && !umount("tmpfs"));
		CHECK(!mount("tmpfs", "tmpfs", "tmpfs", 0, NULL) && mode_of("tmpfs") == 01777 && !umount("tmpfs"));
	} else CHECK(errno == EPERM);
	CHECK(!chdir("/") && !system("rm -rf /tmp/perms"));
	puts("perms ok");
	return 0;
}
