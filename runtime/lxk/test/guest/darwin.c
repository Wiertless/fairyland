// Places where Darwin's calls look like Linux's and are not: SEEK_DATA/SEEK_HOLE have each other's numbers, unlink of a
// directory, links to symlinks, transfers above 2 GiB, what accept hands on, buffer sizes, sharing a UDP port.
// Prints "darwin ok".
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("darwin FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)

static int sparse(void) {
	enum { M = 1 << 20 };
	int fd = open("sparse", O_RDWR | O_CREAT | O_TRUNC, 0600);
	static char page[65536], q[65536];
	memset(page, 'd', sizeof page);
	CHECK(fd >= 0 && pwrite(fd, page, sizeof page, 0) == sizeof page && pwrite(fd, page, sizeof page, 8 * M) == sizeof page && !ftruncate(fd, 16 * M));
	fsync(fd);
	// walked as cp does: every byte that is not zero lies in what SEEK_DATA .. SEEK_HOLE give
	off_t at = 0, data = 0;
	int runs = 0;
	while (1) {
		off_t d = lseek(fd, at, SEEK_DATA);
		if (d < 0) { CHECK(errno == ENXIO); break; }
		off_t h = lseek(fd, d, SEEK_HOLE);
		CHECK(d >= at && h > d && h <= 16 * M);
		data += h - d;
		at = h;
		runs++;
		if (h == 16 * M) break;
	}
	CHECK(data >= 2 * (off_t)sizeof page && runs >= 1);
	int first = 0, second = 0;
	for (off_t d, o = 0; (d = lseek(fd, o, SEEK_DATA)) >= 0; o = lseek(fd, d, SEEK_HOLE)) {
		off_t h = lseek(fd, d, SEEK_HOLE);
		first |= d <= 0 && h >= (off_t)sizeof page;
		second |= d <= 8 * M && h >= 8 * M + (off_t)sizeof page;
		if (h == 16 * M) break;
	}
	CHECK(first && second);
	CHECK(lseek(fd, 16 * M, SEEK_DATA) == -1 && errno == ENXIO);
	CHECK(lseek(fd, 0, 9) == -1 && errno == EINVAL);
	CHECK(pread(fd, q, sizeof q, 8 * M) == sizeof q && !memcmp(q, page, sizeof q));
	close(fd);
	return 0;
}

static int names(void) {
	struct stat a, b;
	char l[64] = {0};
	CHECK(!mkdir("dir", 0700));
	CHECK(unlink("dir") == -1 && errno == EISDIR);
	CHECK(!remove("dir") && access("dir", F_OK) == -1);  // the C library looks for that EISDIR
	int fd = open("target", O_WRONLY | O_CREAT, 0600);
	CHECK(fd >= 0 && write(fd, "t", 1) == 1);
	CHECK(!symlink("target", "sym") && !symlink("/nowhere/at/all", "dangling"));
	CHECK(!link("sym", "hard") && !lstat("hard", &a) && S_ISLNK(a.st_mode));  // of the symlink, not of what it names
	CHECK(readlink("hard", l, sizeof l) == 6 && !strcmp(l, "target"));
	CHECK(!link("dangling", "hard2") && readlink("hard2", l, sizeof l) == 15);
	CHECK(!linkat(AT_FDCWD, "sym", AT_FDCWD, "hard3", AT_SYMLINK_FOLLOW));
	CHECK(!lstat("hard3", &a) && !stat("target", &b) && S_ISREG(a.st_mode) && a.st_ino == b.st_ino && a.st_nlink == 2);
	CHECK(linkat(AT_FDCWD, "sym", AT_FDCWD, "hard4", 0x8000) == -1 && errno == EINVAL);
	CHECK(link("target", "hard3") == -1 && errno == EEXIST);
	close(fd);
	return 0;
}

static int large(void) {
	size_t n = (size_t)3 << 30;
	char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	CHECK(m != MAP_FAILED);
	int fd = open("/dev/null", O_RDWR), f = open("small", O_RDWR | O_CREAT, 0600);
	CHECK(fd >= 0 && f >= 0);
	CHECK(write(fd, m, n) == 0x7ffff000);
	struct iovec v[2] = {{m, 0x40000000}, {m, 0x60000000}};
	ssize_t k = writev(fd, v, 2);
	CHECK(k > 0 && k <= 0x7ffff000);
	CHECK(write(f, "abc", 3) == 3);
	CHECK(pread(f, m, n, 0) == 3 && !lseek(f, 0, SEEK_SET) && read(f, m, n) == 3 && !memcmp(m, "abc", 3));
	close(fd), close(f), munmap(m, n);
	return 0;
}

static int accepted(void) {
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	socklen_t l = sizeof a;
	struct sockaddr_un u = {.sun_family = AF_UNIX, .sun_path = "sock"};
	for (int un = 0; un < 2; un++) {
		int s = socket(un ? AF_UNIX : AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), c = socket(un ? AF_UNIX : AF_INET, SOCK_STREAM, 0);
		const struct sockaddr *sa = un ? (struct sockaddr *)&u : (struct sockaddr *)&a;
		CHECK(s >= 0 && !bind(s, sa, un ? sizeof u : l) && !listen(s, 4));
		if (!un) CHECK(!getsockname(s, (struct sockaddr *)&a, &l));
		CHECK(!connect(c, sa, un ? sizeof u : l));
		struct pollfd p = {s, POLLIN, 0};
		CHECK(poll(&p, 1, 2000) == 1);
		int r = accept(s, NULL, NULL);
		CHECK(r >= 0 && !(fcntl(r, F_GETFL) & O_NONBLOCK));  // the listener's flag is its own
		pid_t k = fork();
		if (!k) { usleep(50000); _exit(write(c, "w", 1) != 1); }
		char b;
		CHECK(read(r, &b, 1) == 1 && b == 'w');
		close(r), close(c), close(s);
		if (un) unlink("sock");
	}
	return 0;
}

static int buffers(void) {  // a message of 100 KB goes out before anybody reads: programs that talk to themselves count on it
	int sv[2];
	static char b[100000], q[100000];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv) && !fcntl(sv[0], F_SETFL, O_NONBLOCK));
	memset(b, 'b', sizeof b);
	CHECK(write(sv[0], b, sizeof b) == sizeof b);
	size_t got = 0;
	while (got < sizeof q) { ssize_t k = read(sv[1], q + got, sizeof q - got); CHECK(k > 0); got += (size_t)k; }
	CHECK(!memcmp(b, q, sizeof b));
	close(sv[0]), close(sv[1]);
	// through a listener too
	struct sockaddr_un u = {.sun_family = AF_UNIX, .sun_path = "sock2"};
	int s = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0), r;
	CHECK(!bind(s, (struct sockaddr *)&u, sizeof u) && !listen(s, 4) && !connect(c, (struct sockaddr *)&u, sizeof u) && (r = accept(s, NULL, NULL)) >= 0);
	CHECK(!fcntl(c, F_SETFL, O_NONBLOCK) && write(c, b, sizeof b) == sizeof b);
	CHECK(!fcntl(r, F_SETFL, O_NONBLOCK) && write(r, b, sizeof b) == sizeof b);
	close(s), close(c), close(r), unlink("sock2");
	int p[2];
	CHECK(!pipe2(p, O_NONBLOCK) && write(p[1], b, 60000) == 60000);
	close(p[0]), close(p[1]);
	return 0;
}

static int udp(void) {  // two mDNS responders on one port
	int s[2], on = 1;
	struct sockaddr_in a = {.sin_family = AF_INET};
	socklen_t l = sizeof a;
	for (int i = 0; i < 2; i++) {
		CHECK((s[i] = socket(AF_INET, SOCK_DGRAM, 0)) >= 0 && !setsockopt(s[i], SOL_SOCKET, SO_REUSEADDR, &on, sizeof on));
		CHECK(!bind(s[i], (struct sockaddr *)&a, l) && !getsockname(s[i], (struct sockaddr *)&a, &l));
	}
	int v = 0;
	l = sizeof v;
	CHECK(!getsockopt(s[0], SOL_SOCKET, SO_REUSEADDR, &v, &l) && v == 1);
	close(s[0]), close(s[1]);
	return 0;
}

static int polls(void) {
	int p[2];
	CHECK(!pipe(p));
	struct pollfd f[3] = {{p[1], POLLWRNORM, 0}, {p[1], POLLWRNORM | POLLOUT, 0}, {p[1], POLLOUT, 0}};
	CHECK(poll(f, 3, 1000) == 3 && f[0].revents == POLLWRNORM && f[1].revents == (POLLWRNORM | POLLOUT) && f[2].revents == POLLOUT);
	struct pollfd r[2] = {{p[0], POLLRDNORM, 0}, {p[0], POLLRDNORM | POLLIN, 0}};
	CHECK(poll(r, 2, 0) == 0 && write(p[1], "x", 1) == 1 && poll(r, 2, 1000) == 2 && r[0].revents == POLLRDNORM && r[1].revents == (POLLRDNORM | POLLIN));
	int nul = open("/dev/null", O_RDWR), rnd = open("/dev/urandom", O_RDONLY);
	struct pollfd n[4] = {{nul, POLLIN, 0}, {nul, POLLOUT, 0}, {p[0], POLLPRI, 0}, {rnd, POLLIN, 0}};
	CHECK(poll(n, 1, 1000) == 1 && n[0].revents == POLLIN);
	CHECK(poll(n, 4, 1000) == 3 && n[0].revents == POLLIN && n[1].revents == POLLOUT && !n[2].revents && n[3].revents == POLLIN);
	fd_set s;
	FD_ZERO(&s);
	FD_SET(nul, &s);
	CHECK(select(nul + 1, &s, NULL, NULL, NULL) == 1 && FD_ISSET(nul, &s));
	close(p[0]), close(p[1]), close(nul), close(rnd);
	return 0;
}

int main(void) {
	char d[] = "/tmp/darwin-XXXXXX", cmd[64];
	alarm(60);
	CHECK(mkdtemp(d) && !chdir(d));
	int r = sparse() || names() || large() || accepted() || buffers() || udp() || polls();
	snprintf(cmd, sizeof cmd, "rm -rf %s", d);
	if (system(cmd)) r = 1;
	if (!r) puts("darwin ok");
	return r;
}
