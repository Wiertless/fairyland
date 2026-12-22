// Path lookups must never be stale: names change under a process (by itself and by another one) between two
// lookups of the same path, and symlinks in the middle of a path resolve as on Linux. Also the mount table as
// another process changes it (root, where mount works). Prints "pathcache ok".
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define D "/tmp/pathcache"
#define CHECK(x) do { if (!(x)) { printf("pathcache: line %d: %s (errno %d %s)\n", __LINE__, #x, errno, strerror(errno)); \
	fflush(stdout); _exit(1); } } while (0)

static void put(const char *p, const char *s) {
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0 && write(fd, s, strlen(s)) == (ssize_t)strlen(s) && !close(fd));
}

static const char *get(const char *p) {  // contents, or "!<errno>"
	static char b[64];
	int fd = open(p, O_RDONLY);
	if (fd < 0) { snprintf(b, sizeof b, "!%d", errno); return b; }
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = 0;
	return b;
}
#define IS(p, s) CHECK(!strcmp(get(p), s))

static int err_of(const char *p) { struct stat st; return stat(p, &st) ? errno : 0; }

// Runs f in another process and waits for it: what it changes, this one must see at its next lookup
static void other(void (*f)(void)) {
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) { f(); _exit(0); }
	int ws;
	CHECK(waitpid(pid, &ws, 0) == pid && !ws);
}

static void to_link(void) { CHECK(!rename(D "/a", D "/a.dir") && !symlink(D "/b", D "/a")); }
static void to_dir(void) { CHECK(!unlink(D "/a") && !rename(D "/a.dir", D "/a")); }
static void relink(void) { CHECK(!symlink("a", D "/l.new") && !rename(D "/l.new", D "/l")); }
static void make_missing(void) { CHECK(!mkdir(D "/new", 0755)); put(D "/new/f", "new"); }
static void swap(void) { CHECK(!rename(D "/b", D "/t") && !rename(D "/x", D "/b") && !rename(D "/t", D "/x")); }

static void names(void) {
	CHECK(!mkdir(D "/a", 0755) && !mkdir(D "/b", 0755) && !mkdir(D "/x", 0755) && !mkdir(D "/x/y", 0755) &&
	      !mkdir(D "/c", 0755));
	put(D "/a/f", "one");
	put(D "/b/f", "two");
	put(D "/x/f", "x");
	put(D "/c/f", "c");
	CHECK(!symlink("../x/y", D "/c/l") && !symlink(D "/b", D "/l") && !symlink("loop", D "/loop"));
	for (int i = 0; i < 3; i++) {
		IS(D "/a/f", "one");
		other(to_link);
		IS(D "/a/f", "two");  // a directory became an absolute symlink
		struct stat st;
		CHECK(!lstat(D "/a", &st) && S_ISLNK(st.st_mode));
		CHECK(!stat(D "/a", &st) && S_ISDIR(st.st_mode));
		CHECK(!lstat(D "/a/", &st) && S_ISDIR(st.st_mode));
		CHECK(!lstat(D "/a/f", &st) && S_ISREG(st.st_mode));
		CHECK(open(D "/a", O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP);
		other(to_dir);
		IS(D "/a/f", "one");
		CHECK(!lstat(D "/a", &st) && S_ISDIR(st.st_mode));
	}
	IS(D "/l/f", "two");
	other(relink);
	IS(D "/l/f", "one");
	IS(D "/c/l/../f", "x");      // ".." of where the link leads, not of where it is
	IS(D "//c/./l/.././f", "x");
	IS(D "/c/../c/f", "c");
	CHECK(err_of(D "/loop/f") == ELOOP && err_of(D "/loop") == ELOOP);
	CHECK(err_of(D "/new/f") == ENOENT);
	other(make_missing);
	IS(D "/new/f", "new");
	CHECK(err_of(D "/a/f/g") == ENOTDIR);
	CHECK(err_of(D "/l/nothing/g") == ENOENT);
	IS(D "/b/f", "two");
	other(swap);
	IS(D "/b/f", "x");
	other(swap);
	IS(D "/b/f", "two");
}

// Another user's search permission, taken away and given back by root between two lookups
static void perms(void) {
	if (getuid()) return;
	CHECK(!mkdir(D "/p", 0755) && !mkdir(D "/p/q", 0755));
	put(D "/p/q/f", "perm");
	CHECK(!symlink("p", D "/pl"));
	int go[2], back[2];
	CHECK(!pipe(go) && !pipe(back));
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		close(go[1]);
		close(back[0]);
		CHECK(!setgid(65534) && !setuid(65534));
		char c;
		while (read(go[0], &c, 1) == 1) {
			if (c == 'y') { IS(D "/p/q/f", "perm"); IS(D "/pl/q/f", "perm"); }
			else { CHECK(err_of(D "/p/q/f") == EACCES); CHECK(err_of(D "/pl/q/f") == EACCES); CHECK(err_of(D "/p/q/none") == EACCES); }
			CHECK(write(back[1], &c, 1) == 1);
		}
		_exit(0);
	}
	close(go[0]);
	close(back[1]);
	for (int i = 0; i < 6; i++) {
		char c = i & 1 ? 'n' : 'y';
		CHECK(!chmod(D "/p", i & 1 ? 0700 : 0755));
		CHECK(write(go[1], &c, 1) == 1 && read(back[0], &c, 1) == 1);
	}
	close(go[1]);
	close(back[0]);
	int ws;
	CHECK(waitpid(pid, &ws, 0) == pid && !ws);
}

static long fstype(const char *p) { struct statfs s; CHECK(!statfs(p, &s)); return (long)s.f_type; }

// A child that has looked at the mount table sees what its parent mounts afterwards
static void mounts(void) {
	if (getuid()) return;
	CHECK(!mkdir(D "/m", 0755));
	int go[2], back[2];
	CHECK(!pipe(go) && !pipe(back));
	pid_t pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		close(go[1]);
		close(back[0]);
		char c;
		while (read(go[0], &c, 1) == 1) {
			struct stat a, b;
			CHECK(!stat(D, &a) && !stat(D "/m", &b));
			CHECK((fstype(D "/m") == 0x01021994) == (c == 'm'));
			CHECK(c != 'm' || a.st_dev != b.st_dev);
			CHECK(write(back[1], &c, 1) == 1);
		}
		_exit(0);
	}
	close(go[0]);
	close(back[1]);
	char c = 'u';
	CHECK(write(go[1], &c, 1) == 1 && read(back[0], &c, 1) == 1);
	if (fstype(D) != 0x01021994 && !mount("tmpfs", D "/m", "tmpfs", 0, "")) {  // EPERM natively in a container
		for (int i = 0; i < 4; i++) {
			c = i & 1 ? 'u' : 'm';
			if (i) CHECK(!(i & 1 ? umount(D "/m") : mount("tmpfs", D "/m", "tmpfs", 0, "")));
			CHECK(write(go[1], &c, 1) == 1 && read(back[0], &c, 1) == 1);
		}
	}
	close(go[1]);
	close(back[0]);
	int ws;
	CHECK(waitpid(pid, &ws, 0) == pid && !ws);
}

// Every entry exactly once, whatever the buffer: one that does not fit comes back with the next call
static int entry_no(const char *name) { return name[0] == 'e' ? atoi(name + 1) : -1; }
static void readdirs(void) {
	enum { N = 300 };
	CHECK(!mkdir(D "/many", 0755));
	char p[512];
	for (int i = 0; i < N; i++) {
		int n = snprintf(p, sizeof p, D "/many/e%d", i);
		if (i % 7 == 0) { memset(p + n, '_', (size_t)(i % 250)); p[n + i % 250] = 0; }
		put(p, "");
	}
	int seen[N];
	DIR *d = opendir(D "/many");
	CHECK(d);
	for (int pass = 0; pass < 2; pass++) {
		memset(seen, 0, sizeof seen);
		struct dirent *e;
		int n = 0;
		while ((e = readdir(d))) { n++; int i = entry_no(e->d_name); if (i >= 0) seen[i]++; }
		CHECK(n == N + 2);
		for (int i = 0; i < N; i++) CHECK(seen[i] == 1);
		rewinddir(d);
	}
	CHECK(readdir(d));  // then start over halfway
	rewinddir(d);
	int n = 0;
	while (readdir(d)) n++;
	CHECK(n == N + 2);
	closedir(d);
	int fd = open(D "/many", O_RDONLY | O_DIRECTORY);
	CHECK(fd >= 0);
	memset(seen, 0, sizeof seen);
	static char buf[1024];
	size_t cap = 40;
	int total = 0, refused = 0;
	for (;;) {
		long r = syscall(SYS_getdents64, fd, buf, cap);
		if (r < 0) { CHECK(errno == EINVAL && cap < sizeof buf); cap += 40; refused++; continue; }
		if (!r) break;
		for (long at = 0; at < r;) {
			uint16_t len;
			memcpy(&len, buf + at + 16, 2);
			const char *name = buf + at + 19;
			total++;
			int i = entry_no(name);
			if (i >= 0) seen[i]++;
			at += len;
		}
		cap = 40 + (size_t)(total % 5) * 100;
	}
	close(fd);
	CHECK(total == N + 2 && refused > 0);
	for (int i = 0; i < N; i++) CHECK(seen[i] == 1);
}

int main(void) {
	umask(022);
	CHECK(!system("rm -rf " D) && !mkdir(D, 0755));
	names();
	perms();
	mounts();
	readdirs();
	CHECK(!system("rm -rf " D));
	puts("pathcache ok");
	return 0;
}
