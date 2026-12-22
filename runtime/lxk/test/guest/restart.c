// lxk guest test: SA_RESTART. A helper thread signals the main thread while it blocks, then lets the call finish:
// read, write, wait4, accept, futex go on after the handler; without SA_RESTART, and for poll, nanosleep, futex with
// a timeout and sockets with SO_RCVTIMEO even with it, the call fails with EINTR. Prints "restart ok".
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); _exit(1); } } while (0)

static volatile sig_atomic_t hits;
static void h(int s) { (void)s; hits++; }
static void set(int sig, int flags) {
	struct sigaction sa = {.sa_handler = h, .sa_flags = flags};
	sigaction(sig, &sa, NULL);
}

static pthread_t main_th, th;
static void (*finish)(void);
static void *helper(void *p) {
	(void)p;
	for (int i = 0; i < 3; i++) { usleep(50000); pthread_kill(main_th, SIGUSR1); }
	usleep(50000);
	if (finish) finish();
	return NULL;
}
static void start(void (*f)(void)) { hits = 0; finish = f; pthread_create(&th, NULL, helper, NULL); }
static void done(const char *what) { int n = hits; pthread_join(th, NULL); CHECK(n >= 1, "%s: no signal seen", what); }

static int p[2], ls;
static struct sockaddr_un un = {.sun_family = AF_UNIX, .sun_path = "/tmp/restart.sock"};
static uint32_t word;
static char big[1 << 20];
static size_t drained;

static void f_write(void) { write(p[1], "abc", 3); }
static void f_drain(void) { while (drained < sizeof big) { ssize_t k = read(p[0], big, sizeof big); if (k <= 0) break; drained += (size_t)k; } }
static void f_connect(void) { int s = socket(AF_UNIX, SOCK_STREAM, 0); connect(s, (struct sockaddr *)&un, sizeof un); }
static void f_wake(void) {
	__atomic_store_n(&word, 1, __ATOMIC_SEQ_CST);
	syscall(SYS_futex, &word, 1 | 128, 1, NULL, NULL, 0);
}

int main(void) {
	main_th = pthread_self();
	char b[8] = "";
	ssize_t k;
	pipe(p);

	set(SIGUSR1, SA_RESTART);
	start(f_write);
	k = read(p[0], b, sizeof b);
	CHECK(k == 3 && !memcmp(b, "abc", 3), "read %zd errno %d", k, errno);
	done("read");

	start(f_drain);
	size_t w = 0;
	while (w < sizeof big) {  // a signal after some bytes went out makes the write short, never EINTR
		k = write(p[1], big + w, sizeof big - w);
		CHECK(k > 0, "write %zd errno %d", k, errno);
		w += (size_t)k;
	}
	done("write");

	pid_t c = fork();
	if (!c) { usleep(400000); _exit(7); }
	int st = 0;
	start(NULL);
	k = waitpid(c, &st, 0);
	CHECK(k == c && WEXITSTATUS(st) == 7, "wait4 %zd errno %d", k, errno);
	done("wait4");

	unlink(un.sun_path);
	ls = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(!bind(ls, (struct sockaddr *)&un, sizeof un) && !listen(ls, 1), "listen errno %d", errno);
	start(f_connect);
	int s = accept(ls, NULL, NULL);
	CHECK(s >= 0, "accept errno %d", errno);
	done("accept");
	unlink(un.sun_path);

	start(f_wake);
	k = syscall(SYS_futex, &word, 0 | 128, 0, NULL, NULL, 0);
	CHECK(k == 0 || errno == EAGAIN, "futex errno %d", errno);  // EAGAIN: restarted after the word changed
	CHECK(word == 1, "futex returned early");
	done("futex");

	// EINTR even with SA_RESTART
	struct timespec ts = {5, 0};
	word = 0;
	start(NULL);
	k = syscall(SYS_futex, &word, 0 | 128, 0, &ts, NULL, 0);
	CHECK(k == -1 && errno == EINTR, "futex with timeout: %zd errno %d", k, errno);
	done("futex with timeout");
	start(NULL);
	k = nanosleep(&ts, NULL);
	CHECK(k == -1 && errno == EINTR, "nanosleep: %zd errno %d", k, errno);
	done("nanosleep");
	start(NULL);
	k = poll(&(struct pollfd){.fd = p[0], .events = POLLIN}, 1, 5000);
	CHECK(k == -1 && errno == EINTR, "poll: %zd errno %d", k, errno);
	done("poll");
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &(struct timeval){5, 0}, sizeof(struct timeval));
	start(NULL);
	k = recv(s, b, 1, 0);
	CHECK(k == -1 && errno == EINTR, "recv with SO_RCVTIMEO: %zd errno %d", k, errno);
	done("recv with SO_RCVTIMEO");

	// no SA_RESTART
	set(SIGUSR1, 0);
	start(NULL);
	k = read(p[0], b, 1);
	CHECK(k == -1 && errno == EINTR, "read without SA_RESTART: %zd errno %d", k, errno);
	done("read without SA_RESTART");
	puts("restart ok");
	return 0;
}
