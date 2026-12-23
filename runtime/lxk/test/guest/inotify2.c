// inotify as file managers, editors and config reloaders use it: close-write at the real close, moves between
// watched directories with one cookie, self events, IN_DONT_FOLLOW, many watches, overflow. Prints "inotify2 ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("inotify2 FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)
#define D "/tmp/inotify2"

struct ev { int wd; unsigned mask, cookie; char name[64]; };
static struct ev evs[40000];
static int nev, fd;

// Everything that arrives until nothing has for `quiet` ms
static void drain(int quiet) {
	static char buf[65536] __attribute__((aligned(8)));
	nev = 0;
	struct pollfd p = {fd, POLLIN, 0};
	while (poll(&p, 1, quiet) == 1) {
		ssize_t n = read(fd, buf, sizeof buf);
		if (n <= 0) break;
		for (char *q = buf; q < buf + n;) {
			struct inotify_event *e = (void *)q;
			if (nev < 40000) {
				evs[nev] = (struct ev){e->wd, e->mask, e->cookie, {0}};
				if (e->len) snprintf(evs[nev].name, sizeof evs[nev].name, "%s", e->name);
				nev++;
			}
			q += sizeof *e + e->len;
		}
	}
}
// index of the first event at or after `from` with all of mask (and wd, name if given), -1: none
static int find(int from, int wd, unsigned mask, const char *name) {
	for (int i = from; i < nev; i++)
		if ((evs[i].mask & mask) == mask && (wd < 0 || evs[i].wd == wd) && (!name || !strcmp(evs[i].name, name))) return i;
	return -1;
}
static void put(const char *path, const char *text) {
	int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	CHECK(f >= 0 && write(f, text, strlen(text)) == (ssize_t)strlen(text) && !close(f));
}

int main(void) {
	alarm(60);
	CHECK(!system("rm -rf " D " && mkdir -p " D "/a " D "/b"));
	fd = inotify_init1(IN_NONBLOCK);
	CHECK(fd >= 0);
	int a = inotify_add_watch(fd, D "/a", IN_ALL_EVENTS & ~(IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE));
	int b = inotify_add_watch(fd, D "/b", IN_ALL_EVENTS & ~(IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE));
	CHECK(a > 0 && b > 0 && a != b);

	// close-write comes at the close, after the writes, and only for a writable fd
	int f = open(D "/a/f", O_WRONLY | O_CREAT, 0644);
	CHECK(f >= 0 && write(f, "one", 3) == 3);
	drain(300);
	int c = find(0, a, IN_CREATE, "f");
	CHECK(c >= 0 && find(c, a, IN_MODIFY, "f") >= 0 && find(0, a, IN_CLOSE_WRITE, "f") < 0);
	CHECK(write(f, "two", 3) == 3);
	int d = dup(f);
	CHECK(!close(f));
	drain(300);
	CHECK(find(0, a, IN_CLOSE_WRITE, "f") < 0);
	CHECK(!close(d));
	drain(300);
	CHECK(find(0, a, IN_CLOSE_WRITE, "f") >= 0);
	f = open(D "/a/f", O_RDONLY);
	CHECK(!close(f));
	drain(300);
	CHECK(find(0, a, IN_CLOSE_WRITE, "f") < 0);
	// a shell's redirection: the writer is another process
	CHECK(!system("echo hi > " D "/a/sh"));
	drain(300);
	c = find(0, a, IN_CREATE, "sh");
	int m = find(c, a, IN_MODIFY, "sh");
	CHECK(c >= 0 && m >= 0 && find(m, a, IN_CLOSE_WRITE, "sh") >= 0);

	// a move between two watched directories: one cookie
	CHECK(!rename(D "/a/f", D "/b/g"));
	drain(300);
	int from = find(0, a, IN_MOVED_FROM, "f"), to = find(0, b, IN_MOVED_TO, "g");
	CHECK(from >= 0 && to > from && evs[from].cookie && evs[from].cookie == evs[to].cookie);
	CHECK(find(0, -1, IN_DELETE, NULL) < 0 && find(0, -1, IN_CREATE, NULL) < 0);
	// an atomic save: a temporary file renamed over the old one
	put(D "/b/.tmp", "new");
	drain(300);
	CHECK(!rename(D "/b/.tmp", D "/b/g"));
	drain(300);
	from = find(0, b, IN_MOVED_FROM, ".tmp"), to = find(0, b, IN_MOVED_TO, "g");
	CHECK(from >= 0 && to > from && evs[from].cookie == evs[to].cookie && find(0, b, IN_CREATE, "g") < 0);

	// a watched file and a watched directory moved and deleted: followed
	int g = inotify_add_watch(fd, D "/b/g", IN_MODIFY | IN_MOVE_SELF | IN_DELETE_SELF | IN_CLOSE_WRITE | IN_ATTRIB);
	CHECK(g > 0 && !rename(D "/b/g", D "/a/h"));
	drain(300);
	CHECK(find(0, g, IN_MOVE_SELF, NULL) >= 0);
	put(D "/a/h", "again");
	drain(300);
	CHECK(find(0, g, IN_MODIFY, NULL) >= 0 && find(0, g, IN_CLOSE_WRITE, NULL) >= 0);
	CHECK(!unlink(D "/a/h"));
	drain(300);
	int ds = find(0, g, IN_DELETE_SELF, NULL);
	CHECK(ds >= 0 && find(ds, g, IN_IGNORED, NULL) >= 0 && find(0, a, IN_DELETE, "h") >= 0);
	CHECK(!rename(D "/a", D "/c"));
	drain(300);
	CHECK(find(0, a, IN_MOVE_SELF, NULL) >= 0);
	put(D "/c/after", "x");
	drain(300);
	CHECK(find(0, a, IN_CREATE, "after") >= 0 && find(0, a, IN_CLOSE_WRITE, "after") >= 0);
	CHECK(!unlink(D "/c/after") && !unlink(D "/c/sh") && !rmdir(D "/c"));
	drain(300);
	ds = find(0, a, IN_DELETE_SELF, NULL);
	CHECK(ds >= 0 && find(ds, a, IN_IGNORED, NULL) >= 0);

	// the link itself, not its target
	put(D "/target", "t");
	CHECK(!symlink(D "/target", D "/link"));
	int l = inotify_add_watch(fd, D "/link", IN_ALL_EVENTS | IN_DONT_FOLLOW);
	int t = inotify_add_watch(fd, D "/target", IN_MODIFY);
	CHECK(l > 0 && t > 0 && l != t);
	CHECK(inotify_add_watch(fd, D "/link", IN_MODIFY) == t);
	CHECK(inotify_add_watch(fd, D "/link", IN_MODIFY | IN_DONT_FOLLOW | IN_ONLYDIR) == -1 && errno == ENOTDIR);
	CHECK(!inotify_rm_watch(fd, l) && !inotify_rm_watch(fd, t));

	// one shot
	int o = inotify_add_watch(fd, D "/b", IN_CREATE | IN_ONESHOT);
	CHECK(o == b);
	drain(100);
	put(D "/b/one", "1");
	put(D "/b/two", "2");
	drain(300);
	CHECK(find(0, b, IN_CREATE, NULL) >= 0 && find(0, b, IN_IGNORED, NULL) >= 0 && nev == 2);

	// hundreds of watched files: each reports
	static int w[700];
	char p[128];
	for (int i = 0; i < 700; i++) {
		snprintf(p, sizeof p, D "/w%d", i);
		CHECK(!mkdir(p, 0755));
		w[i] = inotify_add_watch(fd, p, IN_CREATE | IN_MODIFY);
		CHECK(w[i] > 0);
	}
	put(D "/w699/x", "x");
	drain(500);
	CHECK(find(0, w[699], IN_CREATE, "x") >= 0);
	for (int i = 0; i < 700; i++) inotify_rm_watch(fd, w[i]);
	drain(200);
	CHECK(!mkdir(D "/many", 0755));
	int mw = inotify_add_watch(fd, D "/many", IN_MODIFY | IN_CLOSE_WRITE);
	for (int i = 0; i < 400; i++) { snprintf(p, sizeof p, D "/many/%d", i); put(p, ""); }
	drain(500);
	put(D "/many/399", "changed");
	drain(500);
	CHECK(find(0, mw, IN_MODIFY, "399") >= 0 && find(0, mw, IN_CLOSE_WRITE, "399") >= 0);
	inotify_rm_watch(fd, mw);
	drain(200);

	// a folder being filled while somebody watches it (an archive unpacked before the eyes of a file manager): every file
	// is made and closed once, and it does not take for ever
	enum { FILES = 3000 };
	CHECK(!mkdir(D "/fill", 0755));
	int fi = inotify_init1(IN_NONBLOCK), lw = inotify_add_watch(fi, D "/fill", IN_CREATE | IN_CLOSE_WRITE);
	CHECK(fi >= 0 && lw > 0);
	pid_t filler = fork();
	if (!filler) {
		for (int i = 0; i < FILES; i++) { snprintf(p, sizeof p, D "/fill/%d", i); put(p, "content"); }
		_exit(0);
	}
	static unsigned char seen[FILES];
	int closed = 0, order = 1;
	time_t t0 = time(NULL);
	while (closed < FILES && time(NULL) - t0 < 25) {
		static char q[65536] __attribute__((aligned(8)));
		struct pollfd pf = {fi, POLLIN, 0};
		if (poll(&pf, 1, 500) <= 0) continue;
		ssize_t k = read(fi, q, sizeof q);
		for (ssize_t o = 0; o < k;) {
			struct inotify_event *e = (struct inotify_event *)(q + o);
			int i = e->len ? atoi(e->name) : 0;
			if (e->mask & IN_CREATE) seen[i] |= 1;
			if (e->mask & IN_CLOSE_WRITE && !(seen[i] & 2)) order &= seen[i] & 1, seen[i] |= 2, closed++;
			o += (ssize_t)sizeof *e + e->len;
		}
	}
	int fs;
	CHECK(waitpid(filler, &fs, 0) == filler && fs == 0);
	if (closed != FILES) printf("inotify2: %d of %d closes seen\n", closed, FILES);
	CHECK(closed == FILES && order);
	close(fi);

	// a queue nobody reads overflows and says so
	int max = 16384;
	FILE *mf = fopen("/proc/sys/fs/inotify/max_queued_events", "r");
	CHECK(mf && fscanf(mf, "%d", &max) == 1 && !fclose(mf));
	CHECK((mf = fopen("/proc/sys/fs/inotify/max_user_watches", "r")) && !fclose(mf));
	CHECK(!mkdir(D "/flood", 0755));
	int fw = inotify_add_watch(fd, D "/flood", IN_CREATE | IN_DELETE);
	for (int i = 0; i < max + 1000; i++) {
		snprintf(p, sizeof p, D "/flood/%d", i);
		CHECK(!mknod(p, S_IFREG | 0644, 0));
	}
	usleep(500000);
	drain(500);
	CHECK(fw > 0 && find(0, -1, IN_Q_OVERFLOW, NULL) >= 0);
	CHECK(evs[find(0, -1, IN_Q_OVERFLOW, NULL)].wd == -1);
	CHECK(!system("rm -rf " D));
	printf("inotify2 ok\n");
	return 0;
}
